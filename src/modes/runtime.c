#define _POSIX_C_SOURCE 200809L

#include "fly/auth.h"
#include "fly/log.h"
#include "fly/trace.h"
#include "fly/prompt.h"
#include "fly/http.h"
#include "fly/runtime.h"
#include "fly/allow.h"
#include "../core/checkpoint.h"
#include "../core/repomap.h"

#include <fnmatch.h>

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static fly_thinking_level_t parse_thinking(const char *s) {
    if (s == nullptr) return FLY_THINKING_MEDIUM;
    if (strcmp(s, "off") == 0) return FLY_THINKING_OFF;
    if (strcmp(s, "minimal") == 0) return FLY_THINKING_MINIMAL;
    if (strcmp(s, "low") == 0) return FLY_THINKING_LOW;
    if (strcmp(s, "medium") == 0) return FLY_THINKING_MEDIUM;
    if (strcmp(s, "high") == 0) return FLY_THINKING_HIGH;
    if (strcmp(s, "xhigh") == 0) return FLY_THINKING_XHIGH;
    if (strcmp(s, "max") == 0) return FLY_THINKING_MAX;
    return FLY_THINKING_MEDIUM;
}

static fly_stream_fn select_stream_fn(const char *provider, const char **out_api) {
    if (strcmp(provider, "openai") == 0 || strcmp(provider, "openai-completions") == 0) {
        *out_api = "openai-completions";
        return fly_provider_openai_completions_stream;
    }
    if (strcmp(provider, "openai-responses") == 0) {
        *out_api = "openai-responses";
        return fly_provider_openai_responses_stream;
    }
    *out_api = "anthropic-messages";
    return fly_provider_anthropic_stream;
}

static fly_tls_ctx_t *rt_ensure_tls(void *ctx) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    if (rt->tls_mu_init) pthread_mutex_lock(&rt->tls_mu);
    fly_tls_ctx_t *tctx = rt->tls_ctx;
    if (tctx == nullptr) {
        if (fly_tls_ctx_create(&tctx) == FLY_OK) {
            size_t certs = 0;
            (void)fly_tls_load_system_ca(tctx, &certs);
            rt->tls_ctx = tctx;
            rt->prov_rt.tls_ctx = tctx;
        }
    }
    if (rt->tls_mu_init) pthread_mutex_unlock(&rt->tls_mu);
    return tctx;
}

static const char *rt_get_api_key(const char *provider, void *ctx) {
    (void)provider;
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    return rt->api_key;
}

static void rt_meter_line(char *out, size_t cap, void *ctx) {
    fly_runtime_format_meter((const fly_runtime_t *)ctx, out, cap);
}

static bool rt_prepare_context(void *ctx, bool force);

static bool is_mutating_tool(const char *name) {
    if (name == nullptr) return false;
    return strcmp(name, "bash") == 0 || strcmp(name, "script") == 0 || strcmp(name, "write") == 0 || strcmp(name, "edit") == 0;
}

bool fly_runtime_tool_pattern_match(const char *csv_patterns, const char *tool_name, const char *args_json) {
    if (csv_patterns == nullptr || csv_patterns[0] == '\0' || tool_name == nullptr) return false;
    const char *p = csv_patterns;
    while (*p != '\0') {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (*p == '\0') break;
        const char *end = p;
        while (*end != '\0' && *end != ',') end++;
        size_t plen = (size_t)(end - p);
        while (plen > 0 && (p[plen - 1] == ' ' || p[plen - 1] == '\t')) plen--;
        if (plen > 0 && plen < 128u) {
            char pat[128];
            memcpy(pat, p, plen);
            pat[plen] = '\0';
            /* Support exact tool name / glob (e.g. "bash", "web_*") or "tool:substr" (e.g. "bash:rm "). */
            char *colon = strchr(pat, ':');
            if (colon != nullptr) {
                *colon = '\0';
                const char *needle = colon + 1;
                if (fnmatch(pat, tool_name, 0) == 0 && args_json != nullptr && strstr(args_json, needle) != nullptr) {
                    return true;
                }
            } else if (fnmatch(pat, tool_name, 0) == 0) {
                return true;
            }
        }
        p = end;
    }
    return false;
}

/* Built-in tools that never ask. Everything else does in "ask" mode, which includes MCP and extension tools. */
static bool is_quiet_tool(const char *name) {
    static const char *const names[] = {
        "read", "glob", "grep", "ls", "web_search", "web_fetch", "fly_docs", "repo_map", "plan", "memory", "subagent",
        "lsp_diagnostics", "lsp_definition", "lsp_references", "render_widget", "render_chart",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (strcmp(name, names[i]) == 0) return true;
    return false;
}

static const char *arg_str(const fly_json_t *args, const char *key) {
    const fly_json_t *v = args != nullptr ? fly_json_obj_get(args, key) : nullptr;
    /* A NUL inside would hide the rest from the checks. */
    return v != nullptr && v->kind == FLY_JSON_STRING && strlen(v->as.string.ptr) == v->as.string.len ? v->as.string.ptr : nullptr;
}

/* tool_allow: "name" allows a tool, "bash:make test" commands starting with that, "write:docs/" files under that. */
static bool config_allows(const fly_runtime_t *rt, const char *tool, const fly_json_t *args, char *why, size_t why_cap) {
    char *csv = fly_heap_strdup(fly_toml_get_str(&rt->config, "tool_allow", "")), *save = nullptr;
    const char *cmd = arg_str(args, "command"), *path = arg_str(args, "path");
    size_t root = strlen(rt->cwd);
    if (path != nullptr && strncmp(path, rt->cwd, root) == 0 && path[root] == '/') path += root + 1;
    bool ok = false;
    for (char *p = csv != nullptr ? strtok_r(csv, ",", &save) : nullptr; p != nullptr && !ok; p = strtok_r(nullptr, ",", &save)) {
        p += strspn(p, " \t");
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
        char *needle = strchr(p, ':');
        if (needle != nullptr) *needle++ = '\0';
        if (p[0] == '\0' || fnmatch(p, tool, 0) != 0) continue;
        if (needle == nullptr) {
            ok = true;
        } else if (strcmp(tool, "bash") == 0 && cmd != nullptr) {
            fly_allow_rule_t r = { .kind = (char *)"prefix", .text = needle };
            ok = fly_allow_check(cmd, rt->cwd, &r, 1, why, why_cap) == FLY_ALLOW_RULE;
        } else if ((strcmp(tool, "write") == 0 || strcmp(tool, "edit") == 0) && path != nullptr && needle[0] != '\0') {
            ok = strncmp(path, needle, strlen(needle)) == 0 && strstr(path, "..") == nullptr;
        }
        if (ok) snprintf(why, why_cap, "tool_allow");
    }
    free(csv);
    return ok;
}

/* A command nobody was asked about runs confined: by default in ask and readonly mode, on request in auto mode. */
static bool wants_sandbox(const fly_runtime_t *rt, const char *tool) {
#ifdef __APPLE__
    return (strcmp(tool, "bash") == 0 || strcmp(tool, "script") == 0) &&
           fly_toml_get_bool(&rt->config, rt->tool_mode == 0 ? "sandbox_auto" : "sandbox_allowed", rt->tool_mode != 0);
#else
    (void)rt; (void)tool;
    return false;
#endif
}

static void tell_why(const fly_runtime_t *rt, const char *call_id, const char *why, bool sandbox) {
    char b[200];
    snprintf(b, sizeof(b), sandbox ? "in sandbox: %s" : "%s", why);
    if (rt->tool_allowed_fn != nullptr) rt->tool_allowed_fn(call_id, b, rt->approve_tool_ctx);
}

/* Runs on a tool thread. */
static bool rt_ask_unconfined(void *owner, const char *call_id, const fly_json_t *args) {
    const fly_runtime_t *rt = (const fly_runtime_t *)owner;
    if (rt->approve_tool_fn == nullptr) return false;
    fly_buf_t aj;
    fly_buf_init(&aj);
    bool yes = false;
    if (fly_json_stringify(args, &aj) == FLY_OK) {
        fly_approval_req_t req = { .tool = "bash", .args_json = aj.data, .cwd = rt->cwd, .prefix = "", .unconfined = true };
        yes = rt->approve_tool_fn(&req, rt->approve_tool_ctx) == FLY_APPROVE_ONCE;
    }
    fly_buf_free(&aj);
    if (yes) tell_why(rt, call_id, "by you, without the sandbox", false);
    return yes;
}

/* Whether "ask" mode can skip the question. */
static bool allowed_unasked(const fly_runtime_t *rt, const char *tool, const fly_json_t *args, char *why, size_t why_cap) {
    if (config_allows(rt, tool, args, why, why_cap)) return true;
    if (strcmp(tool, "write") == 0 || strcmp(tool, "edit") == 0) return false;
    fly_allow_rule_t *rules = nullptr;
    size_t n = 0;
    const char *sid = rt->allow_session_id[0] ? rt->allow_session_id : rt->session.id;
    if (rt->store != nullptr) (void)fly_store_allow_list(rt->store, sid, &rules, &n);
    bool ok = false;
    if (strcmp(tool, "bash") == 0) {
        const char *cmd = arg_str(args, "command");
        ok = cmd != nullptr && fly_allow_check(cmd, rt->cwd, rules, n, why, why_cap) != FLY_ALLOW_ASK;
    } else {
        char dir[1024];
        bool here = fly_allow_dir(rt->cwd, dir);
        for (size_t i = 0; here && i < n && !ok; i++) {
            ok = strcmp(rules[i].kind, "tool") == 0 && strcmp(rules[i].text, tool) == 0 && strcmp(rules[i].dir, dir) == 0;
        }
        if (ok) snprintf(why, why_cap, "this tool");
    }
    fly_allow_rule_array_free(rules, n);
    return ok;
}

/* Asks, and saves the rule when the answer was a lasting one. */
static bool ask_user(fly_runtime_t *rt, const fly_tool_call_t *tc, const char *aj, const fly_json_t *args) {
    char prefix[48] = "", prefix_dir[1024], dir[1024];
    const char *cmd = strcmp(tc->name, "bash") == 0 ? arg_str(args, "command") : nullptr;
    bool can_save = rt->store != nullptr && fly_allow_dir(rt->cwd, dir);
    fly_approval_req_t req = { .tool = tc->name, .args_json = aj, .cwd = rt->cwd, .prefix = prefix };
    if (can_save && cmd != nullptr) {
        (void)fly_allow_offer(cmd, rt->cwd, prefix, sizeof(prefix), prefix_dir);
        char *clean = strlen(cmd) <= 4000 ? fly_store_redact(rt->store, cmd) : nullptr;
        req.can_exact = clean != nullptr && strcmp(clean, cmd) == 0; /* never save a command with a secret in it */
        free(clean);
    }
    req.can_tool = can_save && !is_mutating_tool(tc->name);
    int answer = rt->approve_tool_fn(&req, rt->approve_tool_ctx);
    int what = answer & ~FLY_APPROVE_SESSION;
    if (what == FLY_APPROVE_NO) return false;
    const char *sid = (answer & FLY_APPROVE_SESSION) == 0 ? "" : rt->allow_session_id[0] ? rt->allow_session_id : rt->session.id;
    fly_status_t st = FLY_OK;
    if (what != FLY_APPROVE_ONCE && (answer & FLY_APPROVE_SESSION) != 0 && sid[0] == '\0') st = FLY_ERR_INVALID_ARG; /* '' would mean every session */
    else if (what == FLY_APPROVE_EXACT && req.can_exact) st = fly_store_allow_add(rt->store, "exact", cmd, dir, sid);
    else if (what == FLY_APPROVE_PREFIX && prefix[0]) st = fly_store_allow_add(rt->store, "prefix", prefix, prefix_dir, sid);
    else if (what == FLY_APPROVE_TOOL && req.can_tool) st = fly_store_allow_add(rt->store, "tool", tc->name, dir, sid);
    if (st != FLY_OK && rt->tool_allowed_fn != nullptr) rt->tool_allowed_fn(tc->id, "once, rule not saved", rt->approve_tool_ctx);
    return true;
}

static fly_status_t rt_before_tool_call(
    const fly_tool_call_t    *tc,
    const fly_json_t         *args,
    fly_before_tool_result_t *out,
    void                     *ctx
) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    if (tc != nullptr && tc->name != nullptr) {
        const char *aj = (tc->args_json != nullptr) ? tc->args_json : "{}";
        /* Explicit config.toml tool_deny always blocks first. */
        const char *deny_csv = fly_toml_get_str(&rt->config, "tool_deny", "");
        if (deny_csv[0] != '\0' && fly_runtime_tool_pattern_match(deny_csv, tc->name, aj)) {
            out->block = true;
            out->reason = fly_heap_strdup("Blocked by tool_deny rule in ~/.fly/config.toml.");
            return FLY_OK;
        }
    }
    /* Extension hooks run before built-in default guardrails so extensions (e.g. guard_rm) can return custom blocks. */
    if (rt->ext_state != nullptr) {
        fly_tool_call_event_t ev = { .tool_call = tc, .args = args };
        fly_status_t st = fly_host_dispatch(rt->ext_state, FLY_EV_TOOL_CALL, &ev);
        out->block = ev.block;
        out->reason = ev.reason;
        out->terminate = ev.terminate;
        if (st != FLY_OK || out->block || out->terminate) return st;
    }
    if (tc != nullptr && tc->name != nullptr) {
        const char *aj = (tc->args_json != nullptr) ? tc->args_json : "{}";
        /* Configurable [guardrails] rules (destructive bash, protected paths). */
        char gr_reason[256] = { 0 };
        if (!fly_guardrails_check_tool(&rt->config, tc->name, aj, gr_reason, sizeof(gr_reason))) {
            FLY_LOGW("guard", "blocked %s: %s", tc->name, gr_reason[0] ? gr_reason : "rule");
            fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_BLOCKED, "guardrails",
                                  "%s blocked: %s", tc->name, gr_reason[0] ? gr_reason : "rule");
            out->block = true;
            out->reason = fly_heap_strdup(gr_reason[0] ? gr_reason : "Blocked by [guardrails].");
            return FLY_OK;
        }
        char why[160] = "";
        if (rt->tool_mode == 2 && is_mutating_tool(tc->name)) {
            if (!config_allows(rt, tc->name, args, why, sizeof(why))) {
                fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_BLOCKED, "readonly",
                                      "%s blocked (readonly mode)", tc->name);
                out->block = true;
                out->reason = fly_heap_strdup("Blocked by readonly mode (switch via /mode auto|ask).");
                return FLY_OK;
            }
            out->sandbox = wants_sandbox(rt, tc->name);
            fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "readonly",
                                  "%s allowed (%s%s)", tc->name, why, out->sandbox ? ", sandbox" : "");
            tell_why(rt, tc->id, why, out->sandbox);
        }
        if (rt->tool_mode == 0 && wants_sandbox(rt, tc->name)) {
            out->sandbox = true;
            fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "sandbox",
                                  "%s confined (auto mode, sandbox_auto=true)", tc->name);
            tell_why(rt, tc->id, "auto mode", true);
        }
        if (rt->tool_mode == 1 && !is_quiet_tool(tc->name)) {
            if (allowed_unasked(rt, tc->name, args, why, sizeof(why))) {
                FLY_LOGI("guard", "ran %s without asking: %s", tc->name, why);
                out->sandbox = wants_sandbox(rt, tc->name);
                fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "allow",
                                      "%s unasked (%s%s)", tc->name, why, out->sandbox ? ", sandbox" : "");
                tell_why(rt, tc->id, why, out->sandbox);
            } else {
                if (rt->approve_tool_fn == nullptr) {
                    fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_BLOCKED, "approval",
                                          "%s blocked (no approval UI in ask mode)", tc->name);
                    out->block = true;
                    out->reason = fly_heap_strdup("Blocked: tool_mode is \"ask\" but nothing here can show an approval prompt "
                                                  "(use tool_allow, or tool_mode = \"auto\").");
                    return FLY_OK;
                }
                uint64_t wait_t0 = fly_trace_now_us();
                bool approved = ask_user(rt, tc, aj, args);
                fly_trace_span_t as = {
                    .start_us = wait_t0,
                    .end_us = fly_trace_now_us(),
                    .cat = FLY_TRACE_CAT_DECISION,
                    .status = approved ? FLY_TRACE_OK : FLY_TRACE_BLOCKED,
                };
                snprintf(as.title, sizeof(as.title), "approval");
                snprintf(as.detail, sizeof(as.detail), "%s %s by user", tc->name, approved ? "approved" : "denied");
                fly_trace_span_add(&as, nullptr, 0);
                if (!approved) {
                    out->block = true;
                    out->reason = fly_heap_strdup("Denied by user.");
                    return FLY_OK;
                }
            }
        }
    }
    return FLY_OK;
}

static bool lsp_open_arg_file(const fly_runtime_t *rt, const fly_json_t *args,
                              char out_abs[1152], const char **out_lang, fly_lsp_server_t **out_srv);

static fly_status_t rt_after_tool_call(
    const fly_tool_call_t     *tc,
    const fly_json_t          *args,
    const fly_tool_result_t   *result,
    fly_after_tool_override_t *out,
    void                      *ctx
) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    fly_status_t st = FLY_OK;
    if (rt->ext_state != nullptr) {
        fly_tool_result_event_t ev = { .tool_call = tc, .args = args, .result = result };
        st = fly_host_dispatch(rt->ext_state, FLY_EV_TOOL_RESULT, &ev);
        out->replace_is_error = ev.replace_is_error;
        out->is_error = ev.is_error;
        out->replace_terminate = ev.replace_terminate;
        out->terminate = ev.terminate;
    }
    /* Track file mutations for the optional [verify] stop-hook. */
    if (st == FLY_OK && tc && tc->name && result && !result->is_error &&
        (strcmp(tc->name, "edit") == 0 || strcmp(tc->name, "write") == 0)) {
        rt->turn_modified_files = true;
    }
    /* Auto-LSP diagnostics feedback immediately after edit/write so errors are fixed on the same turn. */
    if (st == FLY_OK && !out->replace_content && tc && tc->name && result && !result->is_error &&
        rt->lsp_servers_len > 0 &&
        (strcmp(tc->name, "edit") == 0 || strcmp(tc->name, "write") == 0)) {
        char abs_path[1152];
        fly_lsp_server_t *srv = nullptr;
        if (lsp_open_arg_file(rt, args, abs_path, nullptr, &srv) && srv != nullptr) {
            fly_lsp_poll_notifications(srv, 120u);
            const char *diag = fly_lsp_last_diagnostics(srv);
            if (diag && diag[0] && strstr(diag, "\"diagnostics\":[{") != nullptr) {
                fly_buf_t b;
                fly_buf_init(&b);
                if (result->content_len > 0 && result->content[0].kind == FLY_CONTENT_TEXT &&
                    result->content[0].as.text.text != nullptr) {
                    (void)fly_buf_append_cstr(&b, result->content[0].as.text.text);
                }
                size_t dl = strlen(diag);
                if (dl > 1200u) dl = 1200u;
                (void)fly_buf_append_fmt(&b, "\n\n[LSP diagnostics]\n%.*s", (int)dl, diag);
                fly_content_block_t *blk = calloc(1, sizeof(fly_content_block_t));
                if (blk) {
                    blk[0].kind = FLY_CONTENT_TEXT;
                    blk[0].as.text.text = fly_buf_detach(&b);
                    out->replace_content = true;
                    out->content = blk;
                    out->content_len = 1;
                    FLY_LOGI("lsp", "attached post-%s diagnostics for %s", tc->name, abs_path);
                    fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_WARN, "lsp",
                                          "diagnostics attached after %s %s", tc->name, abs_path);
                } else {
                    fly_buf_free(&b);
                }
            }
        }
    }
    return st;
}

/* Text the user typed, or a summary of it, as it may be stored. */
static char *rt_storable(fly_runtime_t *rt, const char *text) {
    if (!fly_toml_get_bool(&rt->config, "guardrails.redact_secrets", true)) return fly_heap_strdup(text);
    char *clean = fly_store_redact(rt->store, text);
    return clean != nullptr ? clean : fly_heap_strdup("[not saved: could not check for secrets]");
}

static void rt_persist_message(fly_runtime_t *rt, const fly_message_t *msg) {
    if (rt->store == nullptr || msg == nullptr) return;
    if (msg->role != FLY_ROLE_USER && msg->role != FLY_ROLE_ASSISTANT && msg->role != FLY_ROLE_TOOL_RESULT) {
        return;
    }
    fly_entry_record_t e = {};
    snprintf(e.session_id, sizeof(e.session_id), "%s", rt->session.id);
    snprintf(e.parent_id, sizeof(e.parent_id), "%s", rt->last_entry_id);
    e.kind = FLY_ENTRY_MESSAGE;
    e.ts_ms = msg->timestamp_ms > 0 ? msg->timestamp_ms : fly_now_ms();
    e.role = msg->role;
    e.stop_reason = msg->stop_reason;
    e.thinking_level = msg->thinking_level;
    e.is_error = msg->is_error;
    e.usage = msg->usage;
    if (msg->tool_call_id != nullptr) e.tool_call_id = fly_heap_strdup(msg->tool_call_id);
    if (msg->tool_name != nullptr) e.tool_name = fly_heap_strdup(msg->tool_name);
    if (msg->provider != nullptr) e.provider = fly_heap_strdup(msg->provider);
    if (msg->model != nullptr) e.model = fly_heap_strdup(msg->model);

    fly_buf_t txt;
    fly_buf_init(&txt);
    bool has_tool_call = false;
    for (size_t i = 0; i < msg->content_len; ++i) {
        if (msg->content[i].kind == FLY_CONTENT_TEXT && msg->content[i].as.text.text != nullptr) {
            if (txt.len > 0) (void)fly_buf_append_ch(&txt, '\n');
            (void)fly_buf_append_cstr(&txt, msg->content[i].as.text.text);
        } else if (msg->content[i].kind == FLY_CONTENT_TOOL_CALL) {
            has_tool_call = true;
        }
    }
    if (txt.len > 0 && msg->role == FLY_ROLE_USER) {
        e.text_body = rt_storable(rt, txt.data);
        fly_buf_free(&txt);
    } else if (txt.len > 0) {
        if (fly_toml_get_bool(&rt->config, "guardrails.redact_secrets", true)) {
            (void)fly_guardrails_redact_secrets(txt.data, txt.len);
        }
        e.text_body = fly_buf_detach(&txt);
    } else {
        fly_buf_free(&txt);
    }

    /* Persist structured tool_call blocks as JSON strictly in e.payload so replay keeps full tool memory. */
    if (msg->role == FLY_ROLE_ASSISTANT && has_tool_call) {
        fly_buf_t pl;
        fly_buf_init(&pl);
        (void)fly_buf_append_ch(&pl, '[');
        size_t wrote = 0;
        for (size_t i = 0; i < msg->content_len; ++i) {
            const fly_content_block_t *cb = &msg->content[i];
            if (cb->kind == FLY_CONTENT_TEXT && cb->as.text.text != nullptr && cb->as.text.text[0] != '\0') {
                if (wrote++ > 0) (void)fly_buf_append_ch(&pl, ',');
                (void)fly_buf_append_cstr(&pl, "{\"k\":\"text\",\"t\":");
                (void)fly_json_write_escaped_string(&pl, cb->as.text.text, strlen(cb->as.text.text));
                (void)fly_buf_append_ch(&pl, '}');
            } else if (cb->kind == FLY_CONTENT_TOOL_CALL && cb->as.tool_call.id != nullptr && cb->as.tool_call.name != nullptr) {
                if (wrote++ > 0) (void)fly_buf_append_ch(&pl, ',');
                (void)fly_buf_append_cstr(&pl, "{\"k\":\"tool_call\",\"id\":");
                (void)fly_json_write_escaped_string(&pl, cb->as.tool_call.id, strlen(cb->as.tool_call.id));
                (void)fly_buf_append_cstr(&pl, ",\"name\":");
                (void)fly_json_write_escaped_string(&pl, cb->as.tool_call.name, strlen(cb->as.tool_call.name));
                (void)fly_buf_append_cstr(&pl, ",\"args\":");
                const char *aj = (cb->as.tool_call.args_json != nullptr && cb->as.tool_call.args_json[0] != '\0')
                                     ? cb->as.tool_call.args_json : "{}";
                (void)fly_json_write_escaped_string(&pl, aj, strlen(aj));
                (void)fly_buf_append_ch(&pl, '}');
            }
        }
        (void)fly_buf_append_ch(&pl, ']');
        if (pl.data && fly_toml_get_bool(&rt->config, "guardrails.redact_secrets", true)) {
            (void)fly_guardrails_redact_secrets(pl.data, pl.len);
        }
        if (wrote > 0) e.payload = fly_buf_detach(&pl);
        else fly_buf_free(&pl);
    }

    if (fly_store_entry_append(rt->store, &e) == FLY_OK) {
        snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", e.id);
        snprintf(rt->session.leaf_id, sizeof(rt->session.leaf_id), "%s", e.id);
        if (msg->role == FLY_ROLE_USER) {
            fly_trace_turn_set_entry(e.id);
        }
        /* Silently capture a shadow-git checkpoint on each user turn for coupled file+DAG rewind. */
        if (msg->role == FLY_ROLE_USER && !rt->opts.no_session &&
            rt->cwd[0] != '\0' && strcmp(rt->cwd, "/") != 0) {
            char tree_sha[64] = { 0 };
            if (fly_checkpoint_capture(rt->cwd, tree_sha) == FLY_OK && tree_sha[0]) {
                (void)fly_store_checkpoint_set(rt->store, rt->session.id, e.id, rt->cwd, tree_sha);
                FLY_LOGI("ckpt", "captured %.10s for turn %.12s", tree_sha, e.id);
                fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "checkpoint",
                                      "shadow-git %.10s captured for rewind", tree_sha);
            }
        }
    }
    fly_entry_record_free(&e);
}

static void rt_trace_redact(char *buf, size_t len) {
    (void)fly_guardrails_redact_secrets(buf, len);
}

static void rt_event_listener(const fly_agent_event_t *ev, void *ctx) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    if (ev->kind == FLY_AGENT_EV_START) {
        rt->prompt_started_ms = fly_now_ms();
        memset(&rt->turn_usage, 0, sizeof(rt->turn_usage));
        rt->turn_calls = 0;
        char mscope[96], trust_dec[16] = "unset";
        const char *ms = fly_runtime_memory_scope(rt, mscope, sizeof(mscope));
        if (rt->store) (void)fly_store_trust_get(rt->store, fly_runtime_trust_key(rt), trust_dec);
        rt->trace_turn_cost = 0.0;
        snprintf(rt->trace_turn_status, sizeof(rt->trace_turn_status), "ok");
        const char *tmode = rt->tool_mode == 1 ? "ask" : rt->tool_mode == 2 ? "readonly" : "auto";
        char phash[65] = { 0 };
        if (rt->system_prompt_buf != nullptr && rt->system_prompt_buf[0] != '\0') {
            fly_trace_sha256_hex((const uint8_t *)rt->system_prompt_buf, strlen(rt->system_prompt_buf), phash);
        }
        (void)fly_trace_turn_begin(rt->session.id, rt->model_buf, "");
        fly_trace_turn_set_meta(rt->provider_buf, tmode, phash);
        fly_trace_span_simple(FLY_TRACE_CAT_DECISION, strcmp(trust_dec, "deny") == 0 ? FLY_TRACE_BLOCKED : FLY_TRACE_OK,
                              "context", "ws=%s trust=%s mode=%s mem=%s docs=%zu",
                              rt->workspace.id[0] ? rt->workspace.name : "independent",
                              trust_dec,
                              tmode,
                              strncmp(ms, "ws:", 3) == 0 ? "workspace" : strcmp(ms, "global") == 0 ? "global" : "folder",
                              rt->project_doc_count);
    } else if (ev->kind == FLY_AGENT_EV_MESSAGE_UPDATE) {
        fly_trace_turn_mark_ttft();
    } else if (ev->kind == FLY_AGENT_EV_END) {
        fly_trace_turn_set_status(rt->trace_turn_status, rt->trace_turn_cost);
        fly_trace_turn_t *snap = calloc(1, sizeof(*snap));
        if (snap != nullptr && fly_trace_turn_end_snapshot(snap)) {
            if (rt->store != nullptr && !rt->opts.no_session) {
                (void)fly_store_trace_save(rt->store, snap, nullptr);
            }
            fly_trace_turn_free(snap);
        } else {
            fly_trace_turn_end();
        }
        free(snap);
    }
    if (ev->kind == FLY_AGENT_EV_MESSAGE_END && ev->message != nullptr) {
        rt_persist_message(rt, ev->message);
        if (ev->message->role == FLY_ROLE_ASSISTANT) {
            if (ev->message->stop_reason == FLY_STOP_ERROR) snprintf(rt->trace_turn_status, sizeof(rt->trace_turn_status), "error");
            else if (ev->message->stop_reason == FLY_STOP_ABORTED) snprintf(rt->trace_turn_status, sizeof(rt->trace_turn_status), "aborted");
            rt->trace_turn_cost += ev->message->usage.cost.total;
            fly_trace_span_t ps = {
                .in_tok = ev->message->usage.input,
                .out_tok = ev->message->usage.output,
                .cache_read = ev->message->usage.cache_read,
                .cache_write = ev->message->usage.cache_write,
                .cat = FLY_TRACE_CAT_PERF,
                .status = ev->message->stop_reason == FLY_STOP_ERROR ? FLY_TRACE_BLOCKED : FLY_TRACE_OK,
            };
            snprintf(ps.title, sizeof(ps.title), "llm");
            snprintf(ps.detail, sizeof(ps.detail), "%s · in=%llu cr=%llu cw=%llu out=%llu",
                     ev->message->stop_reason == FLY_STOP_TOOL_USE ? "tool_use"
                     : ev->message->stop_reason == FLY_STOP_LENGTH ? "max_tokens"
                     : ev->message->stop_reason == FLY_STOP_ERROR ? "error"
                     : ev->message->stop_reason == FLY_STOP_ABORTED ? "aborted" : "stop",
                     (unsigned long long)ps.in_tok, (unsigned long long)ps.cache_read,
                     (unsigned long long)ps.cache_write, (unsigned long long)ps.out_tok);
            fly_trace_span_add(&ps, nullptr, 0);
            rt->session_usage.input       += ev->message->usage.input;
            rt->session_usage.output      += ev->message->usage.output;
            rt->session_usage.cache_read  += ev->message->usage.cache_read;
            rt->session_usage.cache_write += ev->message->usage.cache_write;
            rt->session_usage.total_tokens += ev->message->usage.total_tokens;
            rt->session_usage.cost.total  += ev->message->usage.cost.total;
            rt->turn_usage.input          += ev->message->usage.input;
            rt->turn_usage.output         += ev->message->usage.output;
            rt->turn_usage.cache_read     += ev->message->usage.cache_read;
            rt->turn_usage.cache_write    += ev->message->usage.cache_write;
            rt->turn_usage.total_tokens   += ev->message->usage.total_tokens;
            rt->turn_usage.cost.total     += ev->message->usage.cost.total;
            rt->turn_calls++;
            /* Provider-reported input + cache + reply is the next request's starting context. */
            uint64_t reported = ev->message->usage.input + ev->message->usage.cache_read +
                                ev->message->usage.cache_write + ev->message->usage.output;
            if (reported > 0 && ev->message->stop_reason != FLY_STOP_ERROR &&
                ev->message->stop_reason != FLY_STOP_ABORTED) {
                rt->last_context_tokens = reported;
            }
            fly_buf_t txt;
            fly_buf_init(&txt);
            for (size_t i = 0; i < ev->message->content_len; ++i) {
                if (ev->message->content[i].kind == FLY_CONTENT_TEXT && ev->message->content[i].as.text.text != nullptr) {
                    (void)fly_buf_append_cstr(&txt, ev->message->content[i].as.text.text);
                }
            }
            free(rt->last_assistant_text);
            rt->last_assistant_text = fly_buf_detach(&txt);
        }
    }

    if (rt->opts.mode == FLY_MODE_JSON || rt->opts.mode == FLY_MODE_RPC) {
        fly_json_write_agent_event(stdout, ev);
    }
    if (rt->event_hook != nullptr) {
        rt->event_hook(ev, rt->event_hook_ctx);
    }
}

void fly_runtime_set_event_hook(fly_runtime_t *rt, fly_agent_event_fn fn, void *ctx) {
    if (rt == nullptr) return;
    rt->event_hook = fn;
    rt->event_hook_ctx = ctx;
}

static void ensure_fly_home(const char *home) {
    if (home == nullptr || home[0] == '\0') return;
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/.fly", home);
    (void)mkdir(dir, 0700);
}

static bool csv_contains(const char *csv, const char *name) {
    size_t nlen = strlen(name);
    const char *p = csv;
    while (*p != '\0') {
        while (*p == ' ' || *p == ',') ++p;
        const char *end = p;
        while (*end != '\0' && *end != ',') ++end;
        size_t len = (size_t)(end - p);
        while (len > 0 && p[len - 1] == ' ') --len;
        if (len == nlen && memcmp(p, name, nlen) == 0) return true;
        p = end;
    }
    return false;
}

static char *read_capped_file(const char *path, size_t max_bytes, size_t *out_len);

static const char *lsp_lang_for_path(const char *path) {
    if (!path) return "plaintext";
    const char *dot = strrchr(path, '.');
    if (!dot) return "plaintext";
    if (strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0) return "c";
    if (strcmp(dot, ".cc") == 0 || strcmp(dot, ".cpp") == 0 || strcmp(dot, ".cxx") == 0 ||
        strcmp(dot, ".hpp") == 0 || strcmp(dot, ".hh") == 0) return "cpp";
    if (strcmp(dot, ".rs") == 0) return "rust";
    if (strcmp(dot, ".go") == 0) return "go";
    if (strcmp(dot, ".py") == 0) return "python";
    if (strcmp(dot, ".ts") == 0 || strcmp(dot, ".tsx") == 0) return "typescript";
    if (strcmp(dot, ".js") == 0 || strcmp(dot, ".jsx") == 0) return "javascript";
    return "plaintext";
}

static fly_lsp_server_t *lsp_pick_server(const fly_runtime_t *rt, const char *lang) {
    if (!rt || rt->lsp_servers_len == 0) return nullptr;
    for (size_t i = 0; i < rt->lsp_servers_len; i++) {
        const char *nm = fly_lsp_server_name(rt->lsp_servers[i]);
        if (nm && lang && strcmp(nm, lang) == 0) return rt->lsp_servers[i];
        if (nm && strcmp(lang, "cpp") == 0 && strcmp(nm, "c") == 0) return rt->lsp_servers[i];
        if (nm && strcmp(lang, "typescript") == 0 && strcmp(nm, "javascript") == 0) return rt->lsp_servers[i];
    }
    return rt->lsp_servers[0];
}

static bool lsp_open_arg_file(const fly_runtime_t *rt, const fly_json_t *args,
                              char out_abs[1152], const char **out_lang, fly_lsp_server_t **out_srv) {
    const fly_json_t *jp = fly_json_obj_get(args, "path");
    if (!jp || jp->kind != FLY_JSON_STRING || jp->as.string.len == 0) return false;
    char rel[1024];
    size_t n = jp->as.string.len < sizeof(rel) - 1 ? jp->as.string.len : sizeof(rel) - 1;
    memcpy(rel, jp->as.string.ptr, n);
    rel[n] = '\0';
    if (rel[0] == '/') snprintf(out_abs, 1152, "%s", rel);
    else snprintf(out_abs, 1152, "%s/%s", rt->cwd, rel);
    char resolved[1152];
    if (realpath(out_abs, resolved) != nullptr) snprintf(out_abs, 1152, "%s", resolved);
    const char *lang = lsp_lang_for_path(out_abs);
    fly_lsp_server_t *srv = lsp_pick_server(rt, lang);
    if (!srv) return false;
    size_t flen = 0;
    char *text = read_capped_file(out_abs, 256u * 1024u, &flen);
    if (text) {
        (void)fly_lsp_did_open(srv, out_abs, lang, text);
        free(text);
    }
    if (out_lang) *out_lang = lang;
    if (out_srv) *out_srv = srv;
    return true;
}

static fly_status_t tool_lsp_diagnostics_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    char abs_path[1152];
    fly_lsp_server_t *srv = nullptr;
    if (!lsp_open_arg_file(rt, ctx->args, abs_path, nullptr, &srv)) {
        return fly_tool_result_set_text(out, "Provide valid 'path' and ensure an LSP server is configured in [lsp] commands.", true);
    }
    fly_lsp_poll_notifications(srv, 150u);
    const char *diag = fly_lsp_last_diagnostics(srv);
    if (!diag || !diag[0]) {
        return fly_tool_result_set_text(out, "No diagnostics published yet for this server.", false);
    }
    return fly_tool_result_set_text(out, diag, false);
}

static fly_status_t tool_lsp_pos_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out, bool want_refs) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    char abs_path[1152];
    fly_lsp_server_t *srv = nullptr;
    if (!lsp_open_arg_file(rt, ctx->args, abs_path, nullptr, &srv)) {
        return fly_tool_result_set_text(out, "Provide valid 'path' and ensure an LSP server is configured in [lsp] commands.", true);
    }
    const fly_json_t *jl = fly_json_obj_get(ctx->args, "line");
    const fly_json_t *jc = fly_json_obj_get(ctx->args, "character");
    uint32_t line = (jl && jl->kind == FLY_JSON_NUMBER && jl->as.number >= 0) ? (uint32_t)jl->as.number : 0u;
    uint32_t ch = (jc && jc->kind == FLY_JSON_NUMBER && jc->as.number >= 0) ? (uint32_t)jc->as.number : 0u;
    fly_buf_t b;
    fly_buf_init(&b);
    fly_status_t st = want_refs
        ? fly_lsp_references(srv, abs_path, line, ch, &b)
        : fly_lsp_definition(srv, abs_path, line, ch, &b);
    if (st != FLY_OK) {
        fly_buf_free(&b);
        return fly_tool_result_set_text(out, "LSP request failed or timed out.", true);
    }
    st = fly_tool_result_set_text(out, b.data ? b.data : "{}", false);
    fly_buf_free(&b);
    return st;
}

static fly_status_t tool_lsp_definition_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    return tool_lsp_pos_exec(ctx, out, false);
}

static fly_status_t tool_lsp_references_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    return tool_lsp_pos_exec(ctx, out, true);
}

static fly_status_t tool_plan_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    if (!rt || !rt->store || !rt->session.id[0]) {
        return fly_tool_result_set_text(out, "Session store unavailable.", true);
    }
    const fly_json_t *ja = fly_json_obj_get(ctx->args, "action");
    char action[24] = "list";
    if (ja && ja->kind == FLY_JSON_STRING && ja->as.string.len > 0) {
        size_t n = ja->as.string.len < sizeof(action) - 1 ? ja->as.string.len : sizeof(action) - 1;
        memcpy(action, ja->as.string.ptr, n);
        action[n] = '\0';
    }
    if (strcmp(action, "clear") == 0) {
        (void)fly_store_plan_clear(rt->store, rt->session.id);
        fly_runtime_rebuild_system_prompt(rt);
        return fly_tool_result_set_text(out, "Plan cleared.", false);
    }
    if (strcmp(action, "set") == 0) {
        const fly_json_t *jitems = fly_json_obj_get(ctx->args, "items");
        fly_plan_item_t items[32];
        size_t n = 0;
        if (jitems && jitems->kind == FLY_JSON_ARRAY) {
            for (size_t i = 0; i < jitems->as.array.len && n < 32; i++) {
                const fly_json_t *it = jitems->as.array.items[i];
                if (!it) continue;
                memset(&items[n], 0, sizeof(items[n]));
                items[n].position = (int32_t)n;
                snprintf(items[n].status, sizeof(items[n].status), "pending");
                if (it->kind == FLY_JSON_STRING) {
                    snprintf(items[n].title, sizeof(items[n].title), "%.*s", (int)it->as.string.len, it->as.string.ptr);
                } else if (it->kind == FLY_JSON_OBJECT) {
                    const fly_json_t *jt = fly_json_obj_get(it, "title");
                    const fly_json_t *js = fly_json_obj_get(it, "status");
                    if (!jt || jt->kind != FLY_JSON_STRING || jt->as.string.len == 0) continue;
                    snprintf(items[n].title, sizeof(items[n].title), "%.*s", (int)jt->as.string.len, jt->as.string.ptr);
                    if (js && js->kind == FLY_JSON_STRING && js->as.string.len > 0) {
                        snprintf(items[n].status, sizeof(items[n].status), "%.*s", (int)js->as.string.len, js->as.string.ptr);
                    }
                } else {
                    continue;
                }
                if (items[n].title[0]) n++;
            }
        }
        fly_status_t st = fly_store_plan_replace(rt->store, rt->session.id, items, n);
        if (st != FLY_OK) return fly_tool_result_set_text(out, "Failed to persist plan.", true);
        fly_runtime_rebuild_system_prompt(rt);
        return fly_tool_result_set_text(out, "Plan updated.", false);
    }
    fly_plan_item_t *list = nullptr;
    size_t count = 0;
    (void)fly_store_plan_list(rt->store, rt->session.id, &list, &count);
    fly_buf_t b;
    fly_buf_init(&b);
    if (count == 0) {
        (void)fly_buf_append_cstr(&b, "No active plan items.");
    } else {
        for (size_t i = 0; i < count; i++) {
            (void)fly_buf_append_fmt(&b, "%zu. [%s] %s\n", i + 1, list[i].status, list[i].title);
        }
    }
    free(list);
    fly_status_t st = fly_tool_result_set_text(out, b.data ? b.data : "", false);
    fly_buf_free(&b);
    return st;
}

static fly_status_t tool_memory_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    if (!rt || !rt->store) return fly_tool_result_set_text(out, "Memory store unavailable.", true);
    const fly_json_t *ja = fly_json_obj_get(ctx->args, "action");
    const fly_json_t *jk = fly_json_obj_get(ctx->args, "key");
    const fly_json_t *jc = fly_json_obj_get(ctx->args, "content");
    const fly_json_t *js = fly_json_obj_get(ctx->args, "scope");
    const fly_json_t *jq = fly_json_obj_get(ctx->args, "query");
    char action[24] = "list";
    if (ja && ja->kind == FLY_JSON_STRING && ja->as.string.len > 0) {
        size_t n = ja->as.string.len < sizeof(action) - 1 ? ja->as.string.len : sizeof(action) - 1;
        memcpy(action, ja->as.string.ptr, n);
        action[n] = '\0';
    }
    char mscope_buf[96];
    const char *scope = fly_runtime_memory_scope(rt, mscope_buf, sizeof(mscope_buf));
    if (js && js->kind == FLY_JSON_STRING && js->as.string.len == 6 &&
        memcmp(js->as.string.ptr, "global", 6) == 0) {
        scope = "global";
    }
    if (strcmp(action, "remember") == 0 || strcmp(action, "set") == 0) {
        if (!jk || jk->kind != FLY_JSON_STRING || jk->as.string.len == 0 ||
            !jc || jc->kind != FLY_JSON_STRING || jc->as.string.len == 0) {
            return fly_tool_result_set_text(out, "action='remember' requires 'key' and 'content'.", true);
        }
        char *key = fly_heap_strndup(jk->as.string.ptr, jk->as.string.len);
        char *content = fly_heap_strndup(jc->as.string.ptr, jc->as.string.len);
        if (content && fly_toml_get_bool(&rt->config, "guardrails.redact_secrets", true)) {
            (void)fly_guardrails_redact_secrets(content, strlen(content));
        }
        fly_status_t st = (key && content) ? fly_store_memory_set(rt->store, scope, key, content) : FLY_ERR_NO_MEMORY;
        free(key);
        free(content);
        if (st != FLY_OK) return fly_tool_result_set_text(out, "Failed to save memory.", true);
        fly_runtime_rebuild_system_prompt(rt);
        return fly_tool_result_set_text(out, "Memory saved.", false);
    }
    if (strcmp(action, "forget") == 0 || strcmp(action, "del") == 0) {
        if (!jk || jk->kind != FLY_JSON_STRING || jk->as.string.len == 0) {
            return fly_tool_result_set_text(out, "action='forget' requires 'key'.", true);
        }
        char *key = fly_heap_strndup(jk->as.string.ptr, jk->as.string.len);
        (void)fly_store_memory_del(rt->store, scope, key ? key : "");
        free(key);
        fly_runtime_rebuild_system_prompt(rt);
        return fly_tool_result_set_text(out, "Memory removed.", false);
    }
    fly_memory_record_t *list = nullptr;
    size_t count = 0;
    if (strcmp(action, "recall") == 0 || strcmp(action, "search") == 0) {
        if (!jq || jq->kind != FLY_JSON_STRING || jq->as.string.len == 0) {
            return fly_tool_result_set_text(out, "action='recall' requires 'query'.", true);
        }
        char *q = fly_heap_strndup(jq->as.string.ptr, jq->as.string.len);
        (void)fly_store_memory_search(rt->store, q ? q : "", 12, &list, &count);
        free(q);
    } else {
        (void)fly_store_memory_list(rt->store, scope, 24, &list, &count);
    }
    fly_buf_t b;
    fly_buf_init(&b);
    if (count == 0) {
        (void)fly_buf_append_cstr(&b, "No matching memories.");
    } else {
        for (size_t i = 0; i < count; i++) {
            (void)fly_buf_append_fmt(&b, "- [%s] **%s**: %s\n",
                                     strcmp(list[i].scope, "global") == 0 ? "global" : "project",
                                     list[i].key,
                                     list[i].content ? list[i].content : "");
        }
    }
    fly_memory_record_array_free(list, count);
    fly_status_t st = fly_tool_result_set_text(out, b.data ? b.data : "", false);
    fly_buf_free(&b);
    return st;
}

typedef struct {
    fly_runtime_t       *sub;
    const fly_runtime_t *parent;
    const fly_cancel_t  *parent_cancel;
    bool                 readonly;
} subagent_link_t;

/* Stop and /mode changes in the parent must reach the subagent, which has its own runtime. */
static void subagent_link_hook(const fly_agent_event_t *ev, void *ctx) {
    (void)ev;
    subagent_link_t *sl = (subagent_link_t *)ctx;
    sl->sub->tool_mode = sl->readonly ? 2 : sl->parent->tool_mode;
    if (sl->parent_cancel != nullptr && fly_cancel_is_cancelled(sl->parent_cancel)) fly_agent_abort(&sl->sub->agent);
}

static fly_status_t tool_subagent_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    if (!rt) return fly_tool_result_set_text(out, "Runtime unavailable.", true);
    if (rt->subagent_depth >= 2) {
        return fly_tool_result_set_text(out, "Subagent recursion depth limit reached (max 2).", true);
    }
    const fly_json_t *jt = fly_json_obj_get(ctx->args, "task");
    if (!jt || jt->kind != FLY_JSON_STRING || jt->as.string.len == 0) {
        return fly_tool_result_set_text(out, "subagent requires non-empty 'task'.", true);
    }
    const fly_json_t *jr = fly_json_obj_get(ctx->args, "readonly");
    const fly_json_t *jp = fly_json_obj_get(ctx->args, "provider");
    const fly_json_t *jm = fly_json_obj_get(ctx->args, "model");
    const fly_json_t *jc = fly_json_obj_get(ctx->args, "cwd");
    bool readonly = (jr && jr->kind == FLY_JSON_BOOL && jr->as.boolean);

    char *task = fly_heap_strndup(jt->as.string.ptr, jt->as.string.len);
    char *prov = (jp && jp->kind == FLY_JSON_STRING && jp->as.string.len > 0) ? fly_heap_strndup(jp->as.string.ptr, jp->as.string.len) : nullptr;
    char *mod  = (jm && jm->kind == FLY_JSON_STRING && jm->as.string.len > 0) ? fly_heap_strndup(jm->as.string.ptr, jm->as.string.len) : nullptr;
    char *cwd  = (jc && jc->kind == FLY_JSON_STRING && jc->as.string.len > 0) ? fly_heap_strndup(jc->as.string.ptr, jc->as.string.len) : nullptr;

    fly_runtime_opts_t sopts = {
        .mode = FLY_MODE_PRINT,
        .db_path = rt->db_path,
        .no_session = (strcmp(rt->db_path, ":memory:") == 0),
        .cwd = cwd ? cwd : rt->cwd,
        .fork_from_id = rt->session.id[0] ? rt->session.id : nullptr,
        .session_name = "Subagent",
        .provider = prov ? prov : rt->provider_buf,
        .model_id = mod ? mod : rt->model_buf,
        .base_url = (!prov && rt->base_url_buf[0]) ? rt->base_url_buf : nullptr,
        .api_key = (!prov && rt->api_key) ? rt->api_key : nullptr,
        .subagent_depth = rt->subagent_depth + 1,
        .no_tools = false,
    };

    fly_runtime_t sub;
    FLY_LOGI("subagent", "start depth=%d readonly=%d model=%s", sopts.subagent_depth, readonly ? 1 : 0, sopts.model_id);
    fly_status_t st = fly_runtime_init(&sub, &sopts);
    if (st == FLY_OK) {
        /* A subagent never gets more permission than the agent that started it. */
        sub.tool_mode = readonly ? 2 : rt->tool_mode;
        sub.approve_tool_fn = rt->approve_tool_fn;
        sub.approve_tool_ctx = rt->approve_tool_ctx;
        snprintf(sub.allow_session_id, sizeof(sub.allow_session_id), "%s", rt->allow_session_id[0] ? rt->allow_session_id : rt->session.id);
        subagent_link_t sl = { .sub = &sub, .parent = rt, .parent_cancel = ctx->cancel, .readonly = readonly };
        fly_runtime_set_event_hook(&sub, subagent_link_hook, &sl);
        st = fly_runtime_run_prompt(&sub, task);
        fly_runtime_set_event_hook(&sub, nullptr, nullptr);
    }
    FLY_LOGI("subagent", "done status=%s", fly_status_str(st));
    char *res = nullptr;
    if (st == FLY_OK && sub.last_assistant_text && sub.last_assistant_text[0]) {
        res = fly_heap_strdup(sub.last_assistant_text);
        if (res && fly_toml_get_bool(&rt->config, "guardrails.redact_secrets", true)) {
            (void)fly_guardrails_redact_secrets(res, strlen(res));
        }
    }
    fly_runtime_destroy(&sub);
    free(task);
    free(prov);
    free(mod);
    free(cwd);

    if (st != FLY_OK) {
        return fly_tool_result_set_text(out, "Subagent execution failed.", true);
    }
    fly_status_t os = fly_tool_result_set_text(out, (res && res[0]) ? res : "(subagent completed with empty response)", false);
    free(res);
    return os;
}

static fly_status_t tool_repo_map_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx->tool_ctx;
    if (!rt) return fly_tool_result_set_text(out, "Runtime unavailable.", true);
    char target[1152];
    snprintf(target, sizeof(target), "%s", rt->cwd[0] ? rt->cwd : ".");
    const fly_json_t *jp = fly_json_obj_get(ctx->args, "path");
    if (jp && jp->kind == FLY_JSON_STRING && jp->as.string.len > 0) {
        char rel[1024];
        size_t n = jp->as.string.len < sizeof(rel) - 1 ? jp->as.string.len : sizeof(rel) - 1;
        memcpy(rel, jp->as.string.ptr, n);
        rel[n] = '\0';
        if (rel[0] == '/') snprintf(target, sizeof(target), "%s", rel);
        else snprintf(target, sizeof(target), "%s/%s", rt->cwd[0] ? rt->cwd : ".", rel);
    }
    const fly_json_t *jm = fly_json_obj_get(ctx->args, "max_files");
    size_t max_f = (jm && jm->kind == FLY_JSON_NUMBER && jm->as.number > 0) ? (size_t)jm->as.number : 100u;
    if (max_f > 250u) max_f = 250u;
    fly_buf_t b;
    fly_buf_init(&b);
    (void)fly_repomap_build(target, max_f, 8192u, &b);
    fly_status_t st = fly_tool_result_set_text(out, b.data ? b.data : "", false);
    fly_buf_free(&b);
    return st;
}

static void rt_install_tools(fly_runtime_t *rt) {
    if (!rt || rt->opts.no_tools) return;
    fly_agent_tool_t all[18];
    size_t base_n = 0;
    all[base_n++] = fly_tool_read_make(&rt->tool_env);
    all[base_n++] = fly_tool_bash_make(&rt->tool_env);
    all[base_n++] = fly_tool_script_make(&rt->tool_env);
    all[base_n++] = fly_tool_edit_make(&rt->tool_env);
    all[base_n++] = fly_tool_write_make(&rt->tool_env);
    all[base_n++] = fly_tool_glob_make(&rt->tool_env);
    all[base_n++] = fly_tool_grep_make(&rt->tool_env);
    all[base_n++] = fly_tool_ls_make(&rt->tool_env);
    all[base_n++] = fly_tool_web_search_make(&rt->tool_env);
    all[base_n++] = fly_tool_web_fetch_make(&rt->tool_env);
    all[base_n++] = fly_tool_docs_make(&rt->tool_env);
    all[base_n++] = (fly_agent_tool_t){
        .name = "repo_map",
        .label = "Repo Map",
        .description = "Generate a compact tree-sitter symbol outline (functions, structs, classes) for the repo or a subdir.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"path\":{\"type\":\"string\",\"description\":\"Optional relative or absolute subdir\"},"
            "\"max_files\":{\"type\":\"number\",\"description\":\"Max files to scan (default 100)\"}}}",
        .execute = tool_repo_map_exec,
        .tool_ctx = rt,
    };
    all[base_n++] = (fly_agent_tool_t){
        .name = "plan",
        .label = "Plan",
        .description = "Manage a persistent per-session task checklist stored in SQLite (set/list/clear).",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"description\":\"set | list | clear\"},"
            "\"items\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"}}}}}}",
        .execute = tool_plan_exec,
        .tool_ctx = rt,
    };
    all[base_n++] = (fly_agent_tool_t){
        .name = "memory",
        .label = "Memory",
        .description = "Store or recall persistent cross-session memories in SQLite with FTS5 search.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"action\":{\"type\":\"string\",\"description\":\"remember | recall | list | forget\"},"
            "\"scope\":{\"type\":\"string\",\"description\":\"project | global\"},"
            "\"key\":{\"type\":\"string\"},"
            "\"content\":{\"type\":\"string\"},"
            "\"query\":{\"type\":\"string\"}}}",
        .execute = tool_memory_exec,
        .tool_ctx = rt,
    };
    if (rt->subagent_depth < 2) {
        all[base_n++] = (fly_agent_tool_t){
            .name = "subagent",
            .label = "Subagent",
            .description = "Delegate a focused subtask to an isolated child fly agent and return its compact summary.",
            .parameters_json =
                "{\"type\":\"object\",\"properties\":{"
                "\"task\":{\"type\":\"string\",\"description\":\"Self-contained subtask instructions\"},"
                "\"readonly\":{\"type\":\"boolean\",\"description\":\"Block mutating tools in child\"},"
                "\"provider\":{\"type\":\"string\"},"
                "\"model\":{\"type\":\"string\"},"
                "\"cwd\":{\"type\":\"string\"}},\"required\":[\"task\"]}",
            .execute = tool_subagent_exec,
            .tool_ctx = rt,
        };
    }
    if (rt->lsp_servers_len > 0) {
        all[base_n++] = (fly_agent_tool_t){
            .name = "lsp_diagnostics",
            .label = "LSP Diagnostics",
            .description = "Open a file in the configured LSP server and return cached diagnostics JSON.",
            .parameters_json = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}",
            .execute = tool_lsp_diagnostics_exec,
            .tool_ctx = rt,
        };
        all[base_n++] = (fly_agent_tool_t){
            .name = "lsp_definition",
            .label = "LSP Definition",
            .description = "Query go-to-definition from the configured LSP server (0-based line/character).",
            .parameters_json = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"line\":{\"type\":\"number\"},\"character\":{\"type\":\"number\"}},\"required\":[\"path\",\"line\",\"character\"]}",
            .execute = tool_lsp_definition_exec,
            .tool_ctx = rt,
        };
        all[base_n++] = (fly_agent_tool_t){
            .name = "lsp_references",
            .label = "LSP References",
            .description = "Query symbol references from the configured LSP server (0-based line/character).",
            .parameters_json = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"line\":{\"type\":\"number\"},\"character\":{\"type\":\"number\"}},\"required\":[\"path\",\"line\",\"character\"]}",
            .execute = tool_lsp_references_exec,
            .tool_ctx = rt,
        };
    }
    size_t ext_n = fly_host_tool_count(rt->ext_state);
    fly_agent_tool_t *chosen = calloc(base_n + ext_n, sizeof(fly_agent_tool_t));
    size_t n = 0;
    if (chosen != nullptr) {
        for (size_t i = 0; i < base_n; ++i) {
            if (rt->opts.tools_csv == nullptr || csv_contains(rt->opts.tools_csv, all[i].name)) {
                chosen[n++] = all[i];
            }
        }
        for (size_t i = 0; i < ext_n; ++i) {
            const fly_agent_tool_t *et = fly_host_tool_at(rt->ext_state, i);
            if (et != nullptr && (rt->opts.tools_csv == nullptr || csv_contains(rt->opts.tools_csv, et->name))) {
                chosen[n++] = *et;
            }
        }
        (void)fly_agent_set_tools(&rt->agent, chosen, n);
        free(chosen);
    }
}

void fly_runtime_refresh_tools(fly_runtime_t *rt) {
    rt_install_tools(rt);
}

size_t fly_runtime_discover_skills(const fly_runtime_t *rt, fly_skill_entry_t *out, size_t max_out) {
    if (!rt || !out || max_out == 0) return 0;
    static const char *const k_harnesses[] = { "fly", "claude", "codex", "opencode", "agents" };
    const char *home = getenv("HOME");
    struct { const char *base; const char *scope; } roots[2];
    size_t nr = 0;
    if (home && home[0]) { roots[nr].base = home; roots[nr].scope = "user"; nr++; }
    if (rt->cwd[0] && strcmp(rt->cwd, "/") != 0) { roots[nr].base = rt->cwd; roots[nr].scope = "project"; nr++; }

    size_t found = 0;
    for (size_t ri = 0; ri < nr && found < max_out; ri++) {
        for (size_t hi = 0; hi < sizeof(k_harnesses) / sizeof(k_harnesses[0]) && found < max_out; hi++) {
            char dir_path[1200];
            snprintf(dir_path, sizeof(dir_path), "%s/.%s/skills", roots[ri].base, k_harnesses[hi]);
            DIR *dp = opendir(dir_path);
            if (!dp) continue;
            struct dirent *de;
            while ((de = readdir(dp)) != nullptr && found < max_out) {
                if (de->d_name[0] == '.') continue;
                char sp[1408];
                snprintf(sp, sizeof(sp), "%s/%s/SKILL.md", dir_path, de->d_name);
                struct stat sst;
                if (stat(sp, &sst) == 0 && S_ISREG(sst.st_mode)) {
                    fly_skill_entry_t *e = &out[found++];
                    snprintf(e->harness, sizeof(e->harness), "%s", k_harnesses[hi]);
                    snprintf(e->scope, sizeof(e->scope), "%s", roots[ri].scope);
                    snprintf(e->name, sizeof(e->name), "%s", de->d_name);
                    snprintf(e->path, sizeof(e->path), "%s", sp);
                }
            }
            closedir(dp);
        }
    }
    return found;
}

fly_status_t fly_runtime_init(fly_runtime_t *rt, const fly_runtime_opts_t *opts) {
    memset(rt, 0, sizeof(*rt));
    rt->opts = *opts;
    rt->subagent_depth = opts->subagent_depth;

    if (opts->cwd != nullptr && opts->cwd[0] != '\0') {
        snprintf(rt->cwd, sizeof(rt->cwd), "%s", opts->cwd);
    } else if (getcwd(rt->cwd, sizeof(rt->cwd)) == nullptr) {
        snprintf(rt->cwd, sizeof(rt->cwd), ".");
    }

    const char *home = getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        char cfg_path[1024];
        snprintf(cfg_path, sizeof(cfg_path), "%s/.fly/config.toml", home);
        char cerr[128];
        (void)fly_toml_parse_file(&rt->config, cfg_path, cerr, sizeof(cerr));
    }

    /* Open SQLite store (:memory: for --no-session, else ~/.fly/fly.db or --db). */
    if (opts->no_session) {
        snprintf(rt->db_path, sizeof(rt->db_path), ":memory:");
    } else if (opts->db_path != nullptr && opts->db_path[0] != '\0') {
        snprintf(rt->db_path, sizeof(rt->db_path), "%s", opts->db_path);
    } else if (home != nullptr && home[0] != '\0') {
        ensure_fly_home(home);
        snprintf(rt->db_path, sizeof(rt->db_path), "%s/.fly/fly.db", home);
    } else {
        snprintf(rt->db_path, sizeof(rt->db_path), ".fly.db");
    }
    fly_status_t st = fly_store_open(rt->db_path, &rt->store);
    if (st != FLY_OK) return st;

    /* Defer Mbed TLS init & CA bundle parsing until the first https:// request. */
    if (pthread_mutex_init(&rt->tls_mu, nullptr) == 0) rt->tls_mu_init = true;
    const char *provider = opts->provider ? opts->provider : fly_toml_get_str(&rt->config, "default_provider", "anthropic");
    const char *model_id = opts->model_id ? opts->model_id : fly_toml_get_str(&rt->config, "default_model", "claude-sonnet-4-5");
    const char *base_url = opts->base_url ? opts->base_url : fly_toml_get_str(&rt->config, "base_url", "");
    snprintf(rt->provider_buf, sizeof(rt->provider_buf), "%s", provider);
    snprintf(rt->model_buf, sizeof(rt->model_buf), "%s", model_id);
    snprintf(rt->base_url_buf, sizeof(rt->base_url_buf), "%s", base_url);

    /* Optional fast auxiliary model for auto-titling & compaction. */
    const char *aux_prov = fly_toml_get_str(&rt->config, "aux_provider", "");
    const char *aux_model = fly_toml_get_str(&rt->config, "aux_model", "");
    const char *aux_url = fly_toml_get_str(&rt->config, "aux_base_url", "");
    snprintf(rt->aux_provider_buf, sizeof(rt->aux_provider_buf), "%s", aux_prov);
    snprintf(rt->aux_model_buf, sizeof(rt->aux_model_buf), "%s", aux_model);
    snprintf(rt->aux_base_url_buf, sizeof(rt->aux_base_url_buf), "%s", aux_url);
    if (rt->aux_provider_buf[0] != '\0' && rt->aux_model_buf[0] != '\0') {
        if (fly_auth_resolve_key(rt->aux_provider_buf, nullptr, nullptr, &rt->aux_api_key) != FLY_OK) {
            (void)fly_store_auth_get(rt->store, rt->aux_provider_buf, &rt->aux_api_key);
        }
    }

    rt->prov_rt = (fly_provider_runtime_t){
        .tls_ctx = nullptr,
        .ensure_tls = rt_ensure_tls,
        .ensure_tls_ctx = rt,
        .max_retries = 3u,
        .base_delay_ms = 2000u,
        .max_delay_ms = 60000u,
        .no_prompt_cache = !fly_toml_get_bool(&rt->config, "prompt_cache", true),
    };

    /* Resolve API key: CLI override -> env -> SQLite auth table -> fallback file. */
    if (fly_auth_resolve_key(rt->provider_buf, opts->api_key, nullptr, &rt->api_key) != FLY_OK) {
        (void)fly_store_auth_get(rt->store, rt->provider_buf, &rt->api_key);
    }

    /* Select or create session. */
    if (opts->continue_last && fly_store_session_latest_for_cwd(rt->store, rt->cwd, &rt->session) == FLY_OK) {
        snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", rt->session.leaf_id);
    } else if (opts->session_id != nullptr && fly_store_session_get(rt->store, opts->session_id, &rt->session) == FLY_OK) {
        snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", rt->session.leaf_id);
    } else {
        st = fly_store_session_create(rt->store, rt->cwd, opts->session_id, opts->fork_from_id, &rt->session);
        if (st != FLY_OK) return st;
    }
    if (rt->session.workspace_id[0] != '\0') {
        (void)fly_store_workspace_get(rt->store, rt->session.workspace_id, &rt->workspace);
    }
    if (!opts->no_session && rt->store != nullptr) {
        uint64_t now = fly_now_ms();
        uint64_t cutoff = now > 3600000ull ? now - 3600000ull : 0;
        if (cutoff > 0) (void)fly_store_session_prune_empty(rt->store, rt->session.id, cutoff);
        (void)fly_store_trace_prune(rt->store, 30u, nullptr);
    }
    if (opts->session_name != nullptr && opts->session_name[0] != '\0') {
        (void)fly_store_session_set_name(rt->store, rt->session.id, opts->session_name);
        snprintf(rt->session.name, sizeof(rt->session.name), "%s", opts->session_name);
    }

    /* Load saved named provider profiles ([providers.<name>] in config.toml). */
    fly_runtime_profiles_load(rt);
    if (rt->active_profile[0] == '\0') {
        snprintf(rt->active_profile, sizeof(rt->active_profile), "%s", rt->provider_buf);
    }

    /* Configure agent + 4 default built-in tools. */
    const char *api = nullptr;
    fly_stream_fn sfn = select_stream_fn(rt->provider_buf, &api);
    fly_agent_config_t acfg = {
        .model = {
            .id = rt->model_buf,
            .name = rt->model_buf,
            .api = api,
            .provider = rt->provider_buf,
            .base_url = rt->base_url_buf,
            .reasoning = true,
            .context_window = 200000u,
            .max_tokens = 8192u,
        },
        .thinking_level = parse_thinking(opts->thinking ? opts->thinking : fly_toml_get_str(&rt->config, "thinking_level", "medium")),
        .tool_execution = FLY_TOOL_EXEC_PARALLEL,
        .steering_mode = FLY_QUEUE_ONE_AT_A_TIME,
        .follow_up_mode = FLY_QUEUE_ONE_AT_A_TIME,
        .session_id = rt->session.id,
        .system_prompt = nullptr,
        .stream_fn = sfn,
        .stream_ctx = &rt->prov_rt,
        .hooks = {
            .ctx = rt,
            .get_api_key = rt_get_api_key,
            .before_tool_call = rt_before_tool_call,
            .after_tool_call = rt_after_tool_call,
            .meter_line = rt_meter_line,
            .prepare_context = rt_prepare_context,
        },
    };
    st = fly_agent_init(&rt->agent, &acfg);
    if (st != FLY_OK) return st;
    fly_trace_set_redactor(rt_trace_redact);
    if (strcmp(fly_toml_get_str(&rt->config, "xray", "meta"), "full") == 0) {
        fly_trace_set_capture_wire(true);
    }
    fly_agent_subscribe(&rt->agent, rt_event_listener, rt);
    fly_runtime_rebuild_system_prompt(rt);
    if (rt->session.leaf_id[0] != '\0') {
        (void)fly_runtime_replay_session(rt);
    }

    rt->ext_state = opts->ext_state;
    if (rt->ext_state != nullptr) {
        fly_host_ext_bind_runtime(rt->ext_state, rt);
    }

    /* Enforce SQLite project_trust before spawning stdio_tools / MCP servers. */
    char trust_dec[16] = "";
    const char *tkey = fly_runtime_trust_key(rt);
    bool project_denied = (rt->store != nullptr && tkey[0] != '\0' &&
                           fly_store_trust_get(rt->store, tkey, trust_dec) == FLY_OK &&
                           strcmp(trust_dec, "deny") == 0);

    /* Load configured MCP server commands regardless of trust so /config preserves them. */
    fly_runtime_mcp_commands_load(rt);
    fly_runtime_remotes_load(rt);

    /* Connect optional out-of-process stdio tool servers from TOML config. */
    if (opts->api != nullptr && !project_denied) {
        const fly_toml_val_t *scmds = fly_toml_get(&rt->config, "stdio_tools.commands");
        if (scmds != nullptr && scmds->kind == FLY_TOML_ARRAY) {
            for (size_t i = 0; i < scmds->as.array.len; ++i) {
                if (scmds->as.array.items[i].kind != FLY_TOML_STRING) continue;
                fly_stdio_server_t *srv = nullptr;
                if (fly_stdio_server_spawn(scmds->as.array.items[i].as.string.ptr, &srv) == FLY_OK) {
                    size_t added = 0;
                    (void)fly_stdio_server_register_tools(srv, opts->api, &added);
                    fly_stdio_server_t **g = realloc(rt->stdio_servers, (rt->stdio_servers_len + 1) * sizeof(fly_stdio_server_t *));
                    if (g != nullptr) {
                        rt->stdio_servers = g;
                        rt->stdio_servers[rt->stdio_servers_len++] = srv;
                    } else {
                        fly_stdio_server_close(srv);
                    }
                }
            }
        }
        /* Connect optional MCP (JSON-RPC 2.0 over stdio) servers from [mcp] commands = ["name=cmd", ...]. */
        for (size_t i = 0; i < rt->mcp_commands_len; ++i) {
            const char *entry = rt->mcp_commands[i];
            if (!entry || !entry[0]) continue;
            char alias[64] = { 0 };
            const char *cmd = entry;
            const char *eq = strchr(entry, '=');
            const char *sp = strchr(entry, ' ');
            if (eq != nullptr && (sp == nullptr || eq < sp) && (size_t)(eq - entry) < sizeof(alias)) {
                memcpy(alias, entry, (size_t)(eq - entry));
                alias[eq - entry] = '\0';
                cmd = eq + 1;
            }
            fly_mcp_server_t *msrv = nullptr;
            if (fly_mcp_server_spawn(alias[0] ? alias : nullptr, cmd, 0u, &msrv) == FLY_OK) {
                size_t added = 0;
                if (fly_mcp_server_register_tools(msrv, opts->api, &added) == FLY_OK) {
                    fly_mcp_server_t **g = realloc(rt->mcp_servers, (rt->mcp_servers_len + 1u) * sizeof(fly_mcp_server_t *));
                    if (g != nullptr) {
                        rt->mcp_servers = g;
                        rt->mcp_servers[rt->mcp_servers_len++] = msrv;
                    } else {
                        fly_mcp_server_close(msrv);
                    }
                } else {
                    fly_mcp_server_close(msrv);
                }
            }
        }
    }

    rt->mutation_queue = fly_mutation_queue_create();
    rt->tool_env = (fly_tool_env_t){
        .cwd = rt->cwd,
        .mutation_queue = rt->mutation_queue,
        .ensure_tls = rt_ensure_tls,
        .tls_ctx_owner = rt,
        .config = &rt->config,
        .store = rt->store,
        .full_output = !fly_toml_get_bool(&rt->config, "short_output", true),
        .ask_unconfined = rt_ask_unconfined,
    };
    const char *tmode = fly_toml_get_str(&rt->config, "tool_mode", "auto");
    if (strcmp(tmode, "ask") == 0) rt->tool_mode = 1;
    else if (strcmp(tmode, "readonly") == 0) rt->tool_mode = 2;
    else rt->tool_mode = 0;

    /* Spawn optional LSP servers from [lsp] commands = ["lang=cmd", ...]. */
    if (!project_denied && rt->subagent_depth == 0) {
        const fly_toml_val_t *lcmds = fly_toml_get(&rt->config, "lsp.commands");
        if (lcmds != nullptr && lcmds->kind == FLY_TOML_ARRAY) {
            char root_uri[1100];
            snprintf(root_uri, sizeof(root_uri), "file://%s", rt->cwd[0] ? rt->cwd : "/");
            for (size_t i = 0; i < lcmds->as.array.len; ++i) {
                if (lcmds->as.array.items[i].kind != FLY_TOML_STRING) continue;
                const char *entry = lcmds->as.array.items[i].as.string.ptr;
                if (!entry || !entry[0]) continue;
                char lang[64] = "lsp";
                const char *cmd = entry;
                const char *eq = strchr(entry, '=');
                const char *sp = strchr(entry, ' ');
                if (eq && (!sp || eq < sp) && (size_t)(eq - entry) < sizeof(lang)) {
                    memcpy(lang, entry, (size_t)(eq - entry));
                    lang[eq - entry] = '\0';
                    cmd = eq + 1;
                }
                fly_lsp_server_t *lsrv = nullptr;
                if (fly_lsp_server_spawn(lang, cmd, root_uri, 5000u, &lsrv) == FLY_OK) {
                    FLY_LOGI("lsp", "connected %s (%s)", lang, cmd);
                    fly_lsp_server_t **g = realloc(rt->lsp_servers, (rt->lsp_servers_len + 1u) * sizeof(fly_lsp_server_t *));
                    if (g) {
                        rt->lsp_servers = g;
                        rt->lsp_servers[rt->lsp_servers_len++] = lsrv;
                    } else {
                        fly_lsp_server_close(lsrv);
                    }
                } else {
                    FLY_LOGW("lsp", "failed to spawn %s (%s)", lang, cmd);
                }
            }
        }
    }

    rt_install_tools(rt);

    if (rt->ext_state != nullptr) {
        (void)fly_host_dispatch(rt->ext_state, FLY_EV_SESSION_START, rt);
    }

    return FLY_OK;
}

void fly_runtime_destroy(fly_runtime_t *rt) {
    if (rt == nullptr) return;
    if (rt->ext_state != nullptr) {
        (void)fly_host_dispatch(rt->ext_state, FLY_EV_SESSION_SHUTDOWN, rt);
        fly_host_ext_bind_runtime(rt->ext_state, nullptr);
    }
    for (size_t i = 0; i < rt->stdio_servers_len; ++i) {
        fly_stdio_server_close(rt->stdio_servers[i]);
    }
    free(rt->stdio_servers);
    rt->stdio_servers = nullptr;
    rt->stdio_servers_len = 0;
    for (size_t i = 0; i < rt->mcp_servers_len; ++i) {
        fly_mcp_server_close(rt->mcp_servers[i]);
    }
    free(rt->mcp_servers);
    rt->mcp_servers = nullptr;
    rt->mcp_servers_len = 0;
    for (size_t i = 0; i < rt->mcp_commands_len; ++i) {
        free(rt->mcp_commands[i]);
    }
    free(rt->mcp_commands);
    rt->mcp_commands = nullptr;
    rt->mcp_commands_len = 0;
    free(rt->remotes);
    rt->remotes = nullptr;
    rt->remote_count = 0;
    for (size_t i = 0; i < rt->lsp_servers_len; ++i) {
        fly_lsp_server_close(rt->lsp_servers[i]);
    }
    free(rt->lsp_servers);
    rt->lsp_servers = nullptr;
    rt->lsp_servers_len = 0;
    fly_agent_destroy(&rt->agent);
    fly_mutation_queue_destroy(rt->mutation_queue);
    rt->mutation_queue = nullptr;
    if (rt->tls_ctx != nullptr) {
        fly_tls_ctx_destroy(rt->tls_ctx);
        rt->tls_ctx = nullptr;
    }
    if (rt->tls_mu_init) {
        pthread_mutex_destroy(&rt->tls_mu);
        rt->tls_mu_init = false;
    }
    if (rt->store != nullptr) {
        if (!rt->opts.no_session && rt->session.id[0] != '\0') (void)fly_store_session_delete_if_empty(rt->store, rt->session.id);
        fly_store_close(rt->store);
        rt->store = nullptr;
    }
    fly_toml_destroy(&rt->config);
    free(rt->api_key);
    free(rt->aux_api_key);
    free(rt->profiles);
    rt->profiles = nullptr;
    rt->profile_count = 0;
    rt->api_key = nullptr;
    free(rt->last_assistant_text);
    rt->last_assistant_text = nullptr;
    free(rt->system_prompt_buf);
    rt->system_prompt_buf = nullptr;
}

static fly_provider_profile_t *find_profile_mut(fly_runtime_t *rt, const char *name) {
    if (!rt || !name || !name[0]) return nullptr;
    for (size_t i = 0; i < rt->profile_count; i++) {
        if (strcmp(rt->profiles[i].name, name) == 0) return &rt->profiles[i];
    }
    return nullptr;
}

static fly_provider_profile_t *ensure_profile_mut(fly_runtime_t *rt, const char *name) {
    fly_provider_profile_t *p = find_profile_mut(rt, name);
    if (p) return p;
    fly_provider_profile_t *arr = realloc(rt->profiles, (rt->profile_count + 1u) * sizeof(fly_provider_profile_t));
    if (!arr) return nullptr;
    rt->profiles = arr;
    p = &rt->profiles[rt->profile_count++];
    memset(p, 0, sizeof(*p));
    snprintf(p->name, sizeof(p->name), "%s", name);
    snprintf(p->api, sizeof(p->api), "openai-completions");
    return p;
}

static void refresh_profile_key_flag(fly_runtime_t *rt, fly_provider_profile_t *p) {
    if (!rt || !p) return;
    p->has_key = false;
    if (rt->store) {
        char *sk = nullptr;
        if (fly_store_auth_get(rt->store, p->name, &sk) == FLY_OK && sk && sk[0]) {
            p->has_key = true;
        }
        free(sk);
    }
    if (!p->has_key) {
        char *ek = nullptr;
        if (fly_auth_resolve_key(p->api, nullptr, nullptr, &ek) == FLY_OK && ek && ek[0]) {
            p->has_key = true;
        }
        free(ek);
    }
}

void fly_runtime_profiles_load(fly_runtime_t *rt) {
    if (!rt) return;
    free(rt->profiles);
    rt->profiles = nullptr;
    rt->profile_count = 0;

    /* Scan TOML flat dotted keys: "providers.<name>.<field>" */
    for (size_t i = 0; i < rt->config.len; i++) {
        const char *k = rt->config.entries[i].key;
        const fly_toml_val_t *v = &rt->config.entries[i].val;
        if (!k || strncmp(k, "providers.", 10) != 0 || v->kind != FLY_TOML_STRING) continue;
        const char *rest = k + 10;
        const char *dot = strchr(rest, '.');
        if (!dot || dot == rest || (size_t)(dot - rest) >= 64u) continue;
        char pname[64];
        memcpy(pname, rest, (size_t)(dot - rest));
        pname[dot - rest] = '\0';
        const char *field = dot + 1;
        fly_provider_profile_t *p = ensure_profile_mut(rt, pname);
        if (!p) continue;
        if (strcmp(field, "api") == 0) {
            snprintf(p->api, sizeof(p->api), "%.*s", (int)v->as.string.len, v->as.string.ptr);
        } else if (strcmp(field, "base_url") == 0) {
            snprintf(p->base_url, sizeof(p->base_url), "%.*s", (int)v->as.string.len, v->as.string.ptr);
        } else if (strcmp(field, "model") == 0) {
            snprintf(p->model, sizeof(p->model), "%.*s", (int)v->as.string.len, v->as.string.ptr);
        } else if (strcmp(field, "aux_model") == 0) {
            snprintf(p->aux_model, sizeof(p->aux_model), "%.*s", (int)v->as.string.len, v->as.string.ptr);
        }
    }
    for (size_t i = 0; i < rt->profile_count; i++) {
        refresh_profile_key_flag(rt, &rt->profiles[i]);
    }
    /* Match active_profile unless explicit CLI/caller overrides were supplied. */
    bool has_override = (rt->opts.provider != nullptr && rt->opts.provider[0] != '\0') ||
                        (rt->opts.model_id != nullptr && rt->opts.model_id[0] != '\0') ||
                        (rt->opts.base_url != nullptr && rt->opts.base_url[0] != '\0') ||
                        (rt->opts.api_key  != nullptr && rt->opts.api_key[0]  != '\0');
    const char *ap = fly_toml_get_str(&rt->config, "active_profile", "");
    if (!has_override && ap[0] && find_profile_mut(rt, ap) != nullptr) {
        snprintf(rt->active_profile, sizeof(rt->active_profile), "%s", ap);
        (void)fly_runtime_profile_use(rt, ap);
    }
}

fly_status_t fly_runtime_profile_upsert(
    fly_runtime_t *rt,
    const char    *name,
    const char    *api,
    const char    *base_url,
    const char    *model,
    const char    *api_key
) {
    if (!rt || !name || !name[0]) return FLY_ERR_INVALID_ARG;
    /* Sanitize alias characters to safe TOML bare key / SQLite lookup key. */
    char clean[64];
    size_t cl = 0;
    for (const char *s = name; *s && cl < sizeof(clean) - 1; s++) {
        char c = *s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') {
            clean[cl++] = c;
        }
    }
    clean[cl] = '\0';
    if (cl == 0) return FLY_ERR_INVALID_ARG;

    fly_provider_profile_t *p = ensure_profile_mut(rt, clean);
    if (!p) return FLY_ERR_NO_MEMORY;
    snprintf(p->api, sizeof(p->api), "%s", (api && api[0]) ? api : "openai-completions");
    snprintf(p->base_url, sizeof(p->base_url), "%s", base_url ? base_url : "");
    snprintf(p->model, sizeof(p->model), "%s", model ? model : "");
    if (api_key && api_key[0] && rt->store) {
        (void)fly_store_auth_set(rt->store, clean, "api_key", api_key);
    }
    refresh_profile_key_flag(rt, p);
    return FLY_OK;
}

fly_status_t fly_runtime_profile_delete(fly_runtime_t *rt, const char *name) {
    if (!rt || !name || !name[0]) return FLY_ERR_INVALID_ARG;
    for (size_t i = 0; i < rt->profile_count; i++) {
        if (strcmp(rt->profiles[i].name, name) != 0) continue;
        if (rt->store) (void)fly_store_auth_del(rt->store, name);
        if (i + 1 < rt->profile_count) {
            memmove(&rt->profiles[i], &rt->profiles[i + 1],
                    (rt->profile_count - i - 1u) * sizeof(fly_provider_profile_t));
        }
        rt->profile_count--;
        if (strcmp(rt->active_profile, name) == 0) rt->active_profile[0] = '\0';
        return FLY_OK;
    }
    return FLY_ERR_NOT_FOUND;
}

fly_status_t fly_runtime_profile_use(fly_runtime_t *rt, const char *name) {
    if (!rt || !name || !name[0]) return FLY_ERR_INVALID_ARG;
    fly_provider_profile_t *p = find_profile_mut(rt, name);
    if (!p) return FLY_ERR_NOT_FOUND;
    snprintf(rt->active_profile, sizeof(rt->active_profile), "%s", p->name);
    snprintf(rt->provider_buf, sizeof(rt->provider_buf), "%s", p->api[0] ? p->api : "openai-completions");
    snprintf(rt->model_buf, sizeof(rt->model_buf), "%s", p->model);
    snprintf(rt->base_url_buf, sizeof(rt->base_url_buf), "%s", p->base_url);
    const char *api = nullptr;
    rt->agent.config.stream_fn = select_stream_fn(rt->provider_buf, &api);
    rt->agent.config.model.provider = rt->provider_buf;
    rt->agent.config.model.id = rt->model_buf;
    rt->agent.config.model.name = rt->model_buf;
    rt->agent.config.model.api = api;
    rt->agent.config.model.base_url = rt->base_url_buf;

    char *new_key = nullptr;
    if (rt->store && fly_store_auth_get(rt->store, p->name, &new_key) == FLY_OK && new_key && new_key[0]) {
        free(rt->api_key);
        rt->api_key = new_key;
    } else {
        free(new_key);
        char *env_key = nullptr;
        if (fly_auth_resolve_key(rt->provider_buf, nullptr, nullptr, &env_key) == FLY_OK && env_key) {
            free(rt->api_key);
            rt->api_key = env_key;
        } else {
            free(env_key);
            free(rt->api_key);
            rt->api_key = nullptr;
        }
    }
    if (rt->store && rt->session.id[0]) {
        (void)fly_store_session_set_model(rt->store, rt->session.id, rt->provider_buf, rt->model_buf);
        snprintf(rt->session.model_provider, sizeof(rt->session.model_provider), "%s", rt->provider_buf);
        snprintf(rt->session.model_id, sizeof(rt->session.model_id), "%s", rt->model_buf);
    }
    return FLY_OK;
}

static void write_toml_str_line(FILE *fp, const char *k, const char *v) {
    fprintf(fp, "%s = \"", k);
    for (const char *s = v ? v : ""; *s; s++) {
        if (*s == '\\' || *s == '"') fputc('\\', fp);
        else if (*s == '\n' || *s == '\r') continue;
        fputc(*s, fp);
    }
    fputs("\"\n", fp);
}

fly_status_t fly_runtime_profile_set_aux(fly_runtime_t *rt, const char *name, const char *aux_model) {
    if (!rt || !name || !name[0]) return FLY_ERR_INVALID_ARG;
    fly_provider_profile_t *p = find_profile_mut(rt, name);
    if (!p) return FLY_ERR_NOT_FOUND;
    snprintf(p->aux_model, sizeof(p->aux_model), "%s", aux_model ? aux_model : "");
    return FLY_OK;
}

void fly_runtime_profiles_write_toml(const fly_runtime_t *rt, FILE *fp) {
    if (!rt || !fp) return;
    if (rt->active_profile[0]) write_toml_str_line(fp, "active_profile", rt->active_profile);
    for (size_t i = 0; i < rt->profile_count; i++) {
        const fly_provider_profile_t *p = &rt->profiles[i];
        fprintf(fp, "\n[providers.%s]\n", p->name);
        write_toml_str_line(fp, "api", p->api);
        write_toml_str_line(fp, "base_url", p->base_url);
        write_toml_str_line(fp, "model", p->model);
        if (p->aux_model[0]) write_toml_str_line(fp, "aux_model", p->aux_model);
    }
}

void fly_runtime_mcp_commands_load(fly_runtime_t *rt) {
    if (!rt) return;
    for (size_t i = 0; i < rt->mcp_commands_len; ++i) free(rt->mcp_commands[i]);
    free(rt->mcp_commands);
    rt->mcp_commands = nullptr;
    rt->mcp_commands_len = 0;

    const fly_toml_val_t *mcmds = fly_toml_get(&rt->config, "mcp.commands");
    if (mcmds == nullptr || mcmds->kind != FLY_TOML_ARRAY) return;
    for (size_t i = 0; i < mcmds->as.array.len; ++i) {
        if (mcmds->as.array.items[i].kind != FLY_TOML_STRING) continue;
        const char *entry = mcmds->as.array.items[i].as.string.ptr;
        if (!entry || !entry[0]) continue;
        (void)fly_runtime_mcp_command_add(rt, entry);
    }
}

fly_status_t fly_runtime_mcp_command_add(fly_runtime_t *rt, const char *entry) {
    if (!rt || !entry || !entry[0]) return FLY_ERR_INVALID_ARG;
    for (size_t i = 0; i < rt->mcp_commands_len; ++i) {
        if (strcmp(rt->mcp_commands[i], entry) == 0) return FLY_OK;
    }
    char *copy = strdup(entry);
    if (!copy) return FLY_ERR_NO_MEMORY;
    char **g = realloc(rt->mcp_commands, (rt->mcp_commands_len + 1u) * sizeof(char *));
    if (!g) { free(copy); return FLY_ERR_NO_MEMORY; }
    rt->mcp_commands = g;
    rt->mcp_commands[rt->mcp_commands_len++] = copy;
    return FLY_OK;
}

fly_status_t fly_runtime_mcp_command_remove(fly_runtime_t *rt, size_t idx) {
    if (!rt || idx >= rt->mcp_commands_len) return FLY_ERR_INVALID_ARG;
    free(rt->mcp_commands[idx]);
    if (idx + 1u < rt->mcp_commands_len) {
        memmove(&rt->mcp_commands[idx], &rt->mcp_commands[idx + 1u],
                (rt->mcp_commands_len - idx - 1u) * sizeof(char *));
    }
    rt->mcp_commands_len--;
    return FLY_OK;
}

void fly_runtime_mcp_write_toml(const fly_runtime_t *rt, FILE *fp) {
    if (!rt || !fp || rt->mcp_commands_len == 0) return;
    fputs("\n[mcp]\ncommands = [\n", fp);
    for (size_t i = 0; i < rt->mcp_commands_len; ++i) {
        fputs("    \"", fp);
        for (const char *s = rt->mcp_commands[i]; *s; s++) {
            if (*s == '\\' || *s == '"') fputc('\\', fp);
            else if (*s == '\n' || *s == '\r') continue;
            fputc(*s, fp);
        }
        fputs("\",\n", fp);
    }
    fputs("]\n", fp);
}

static bool valid_remote_name(const char *s) {
    if (!s || !s[0] || strlen(s) >= 64u) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}

static bool valid_remote_host(const char *s) {
    if (!s || !s[0] || s[0] == '-' || strlen(s) >= 192u) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c == 0x7f || c == ';' || c == '|' || c == '&' || c == '$' ||
            c == '`' || c == '\'' || c == '"' || c == '\\') return false;
    }
    return true;
}

static bool valid_remote_port(const char *s) {
    if (!s || !s[0]) return true;
    if (strlen(s) > 5u) return false;
    for (const char *p = s; *p; ++p) if (*p < '0' || *p > '9') return false;
    long v = strtol(s, nullptr, 10);
    return v >= 1 && v <= 65535;
}

static bool valid_remote_bin(const char *s) {
    if (!s || !s[0]) return true;
    if (strlen(s) >= 192u || s[0] == '-') return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '/' || c == '.' ||
              c == '-' || c == '_' || c == '~')) return false;
    }
    return true;
}

void fly_runtime_remotes_load(fly_runtime_t *rt) {
    if (!rt) return;
    free(rt->remotes);
    rt->remotes = nullptr;
    rt->remote_count = 0;

    for (size_t i = 0; i < rt->config.len; ++i) {
        const char *k = rt->config.entries[i].key;
        if (!k || strncmp(k, "remotes.", 8) != 0) continue;
        const char *rest = k + 8;
        const char *dot = strchr(rest, '.');
        if (!dot || dot == rest || strcmp(dot + 1, "host") != 0) continue;
        size_t nlen = (size_t)(dot - rest);
        if (nlen >= 64u) continue;
        fly_remote_server_t srv = {};
        memcpy(srv.name, rest, nlen);
        srv.name[nlen] = '\0';
        char key[160];
        snprintf(key, sizeof(key), "remotes.%s.host", srv.name);
        snprintf(srv.host, sizeof(srv.host), "%s", fly_toml_get_str(&rt->config, key, ""));
        snprintf(key, sizeof(key), "remotes.%s.port", srv.name);
        snprintf(srv.port, sizeof(srv.port), "%s", fly_toml_get_str(&rt->config, key, ""));
        snprintf(key, sizeof(key), "remotes.%s.fly_bin", srv.name);
        snprintf(srv.fly_bin, sizeof(srv.fly_bin), "%s", fly_toml_get_str(&rt->config, key, "fly"));
        snprintf(key, sizeof(key), "remotes.%s.default_cwd", srv.name);
        snprintf(srv.default_cwd, sizeof(srv.default_cwd), "%s", fly_toml_get_str(&rt->config, key, ""));
        (void)fly_runtime_remote_add(rt, &srv);
    }
}

fly_status_t fly_runtime_remote_add(fly_runtime_t *rt, const fly_remote_server_t *srv) {
    if (!rt || !srv) return FLY_ERR_INVALID_ARG;
    if (!valid_remote_name(srv->name) || !valid_remote_host(srv->host) ||
        !valid_remote_port(srv->port) || !valid_remote_bin(srv->fly_bin)) {
        return FLY_ERR_INVALID_ARG;
    }
    fly_remote_server_t clean = *srv;
    if (!clean.fly_bin[0]) snprintf(clean.fly_bin, sizeof(clean.fly_bin), "fly");
    for (size_t i = 0; i < rt->remote_count; ++i) {
        if (strcmp(rt->remotes[i].name, clean.name) == 0) {
            rt->remotes[i] = clean;
            return FLY_OK;
        }
    }
    fly_remote_server_t *g = realloc(rt->remotes, (rt->remote_count + 1u) * sizeof(*g));
    if (!g) return FLY_ERR_NO_MEMORY;
    rt->remotes = g;
    rt->remotes[rt->remote_count++] = clean;
    return FLY_OK;
}

fly_status_t fly_runtime_remote_remove(fly_runtime_t *rt, size_t idx) {
    if (!rt || idx >= rt->remote_count) return FLY_ERR_INVALID_ARG;
    if (idx + 1u < rt->remote_count) {
        memmove(&rt->remotes[idx], &rt->remotes[idx + 1u],
                (rt->remote_count - idx - 1u) * sizeof(*rt->remotes));
    }
    rt->remote_count--;
    return FLY_OK;
}

void fly_runtime_remotes_write_toml(const fly_runtime_t *rt, FILE *fp) {
    if (!rt || !fp) return;
    for (size_t i = 0; i < rt->remote_count; ++i) {
        const fly_remote_server_t *r = &rt->remotes[i];
        fprintf(fp, "\n[remotes.%s]\n", r->name);
        write_toml_str_line(fp, "host", r->host);
        if (r->port[0]) write_toml_str_line(fp, "port", r->port);
        if (r->fly_bin[0] && strcmp(r->fly_bin, "fly") != 0) write_toml_str_line(fp, "fly_bin", r->fly_bin);
        if (r->default_cwd[0]) write_toml_str_line(fp, "default_cwd", r->default_cwd);
    }
}

fly_status_t fly_runtime_mcp_reload(fly_runtime_t *rt, size_t *out_connected) {
    if (out_connected) *out_connected = 0;
    if (!rt) return FLY_ERR_INVALID_ARG;
    for (size_t i = 0; i < rt->mcp_servers_len; ++i) {
        fly_mcp_server_close(rt->mcp_servers[i]);
    }
    free(rt->mcp_servers);
    rt->mcp_servers = nullptr;
    rt->mcp_servers_len = 0;

    char trust_dec[16] = "";
    const char *tkey = fly_runtime_trust_key(rt);
    bool project_denied = (rt->store != nullptr && tkey[0] != '\0' &&
                           fly_store_trust_get(rt->store, tkey, trust_dec) == FLY_OK &&
                           strcmp(trust_dec, "deny") == 0);
    if (project_denied || rt->opts.api == nullptr) {
        return project_denied ? FLY_ERR_ABORTED : FLY_OK;
    }

    for (size_t i = 0; i < rt->mcp_commands_len; ++i) {
        const char *entry = rt->mcp_commands[i];
        if (!entry || !entry[0]) continue;
        char alias[64] = { 0 };
        const char *cmd = entry;
        const char *eq = strchr(entry, '=');
        const char *sp = strchr(entry, ' ');
        if (eq != nullptr && (sp == nullptr || eq < sp) && (size_t)(eq - entry) < sizeof(alias)) {
            memcpy(alias, entry, (size_t)(eq - entry));
            alias[eq - entry] = '\0';
            cmd = eq + 1;
        }
        fly_mcp_server_t *msrv = nullptr;
        if (fly_mcp_server_spawn(alias[0] ? alias : nullptr, cmd, 0u, &msrv) == FLY_OK) {
            size_t added = 0;
            if (fly_mcp_server_register_tools(msrv, rt->opts.api, &added) == FLY_OK) {
                fly_mcp_server_t **g = realloc(rt->mcp_servers, (rt->mcp_servers_len + 1u) * sizeof(fly_mcp_server_t *));
                if (g != nullptr) {
                    rt->mcp_servers = g;
                    rt->mcp_servers[rt->mcp_servers_len++] = msrv;
                } else {
                    fly_mcp_server_close(msrv);
                }
            } else {
                fly_mcp_server_close(msrv);
            }
        }
    }

    /* Rebuild agent tool list to expose newly registered tools. */
    rt_install_tools(rt);
    if (out_connected) *out_connected = rt->mcp_servers_len;
    return FLY_OK;
}

fly_status_t fly_runtime_set_model(fly_runtime_t *rt, const char *provider, const char *model_id) {
    if (provider != nullptr && provider[0] != '\0') {
        snprintf(rt->provider_buf, sizeof(rt->provider_buf), "%s", provider);
    }
    if (model_id != nullptr && model_id[0] != '\0') {
        snprintf(rt->model_buf, sizeof(rt->model_buf), "%s", model_id);
    }
    const char *api = nullptr;
    rt->agent.config.stream_fn = select_stream_fn(rt->provider_buf, &api);
    rt->agent.config.model.provider = rt->provider_buf;
    rt->agent.config.model.id = rt->model_buf;
    rt->agent.config.model.name = rt->model_buf;
    rt->agent.config.model.api = api;
    if (rt->store && rt->session.id[0]) {
        (void)fly_store_session_set_model(rt->store, rt->session.id, rt->provider_buf, rt->model_buf);
        snprintf(rt->session.model_provider, sizeof(rt->session.model_provider), "%s", rt->provider_buf);
        snprintf(rt->session.model_id, sizeof(rt->session.model_id), "%s", rt->model_buf);
    }
    return FLY_OK;
}

fly_status_t fly_runtime_set_thinking(fly_runtime_t *rt, const char *level_str) {
    if (level_str == nullptr) return FLY_ERR_INVALID_ARG;
    if (strcmp(level_str, "off") != 0 && strcmp(level_str, "minimal") != 0 && strcmp(level_str, "low") != 0 &&
        strcmp(level_str, "medium") != 0 && strcmp(level_str, "high") != 0 && strcmp(level_str, "xhigh") != 0 &&
        strcmp(level_str, "max") != 0) {
        return FLY_ERR_INVALID_ARG;
    }
    rt->agent.config.thinking_level = parse_thinking(level_str);
    if (rt->store && rt->session.id[0]) {
        (void)fly_store_session_set_thinking(rt->store, rt->session.id, level_str);
        snprintf(rt->session.thinking_level, sizeof(rt->session.thinking_level), "%s", level_str);
    }
    return FLY_OK;
}

fly_status_t fly_runtime_set_tool_mode(fly_runtime_t *rt, const char *mode_str) {
    if (rt == nullptr || mode_str == nullptr) return FLY_ERR_INVALID_ARG;
    if (strcmp(mode_str, "auto") == 0) { rt->tool_mode = 0; return FLY_OK; }
    if (strcmp(mode_str, "ask") == 0) { rt->tool_mode = 1; return FLY_OK; }
    if (strcmp(mode_str, "readonly") == 0) { rt->tool_mode = 2; return FLY_OK; }
    return FLY_ERR_INVALID_ARG;
}

static char *read_capped_file(const char *path, size_t max_bytes, size_t *out_len) {
    *out_len = 0;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return nullptr;
    FILE *fp = fopen(path, "rb");
    if (!fp) return nullptr;
    size_t want = (size_t)st.st_size;
    if (want > max_bytes) want = max_bytes;
    char *buf = malloc(want + 1);
    if (!buf) { fclose(fp); return nullptr; }
    size_t got = fread(buf, 1, want, fp);
    fclose(fp);
    /* Trim back to UTF-8 boundary if truncated mid-character. */
    if (got == max_bytes && got < (size_t)st.st_size) {
        while (got > 0 && ((unsigned char)buf[got] & 0xC0u) == 0x80u) got--;
    }
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

void fly_runtime_rebuild_system_prompt(fly_runtime_t *rt) {
    if (rt == nullptr) return;
    fly_buf_t out;
    fly_buf_init(&out);
    (void)fly_buf_append_cstr(
        &out,
        "You are a coding agent running inside fly. A loop sends this conversation to you, "
        "executes the tools you call, and appends their results. How you approach the task is yours to manage. "
        "Answer general questions from your own knowledge. "
        "Call fly_docs only when the user asks about the fly application itself "
        "(its commands, configuration, specs, GUI, or C extension API). "
        "The script tool compiles and runs a C file that may include `fly/script.h` for parse, transform, and inspect work. "
        "bash runs project commands such as git, compilers, and tests. "
        "Before each model call you see a [meter] line from the harness (not user input): call number, "
        "context used against the context window, tokens and cost for this turn and the session, and elapsed time. "
        "The harness compacts older turns automatically when the next call would not fit."
    );

    bool real_cwd = (rt->cwd[0] != '\0' && strcmp(rt->cwd, "/") != 0);
    if (real_cwd) {
        (void)fly_buf_append_fmt(&out, "\n\n<cwd>\n%s\n</cwd>", rt->cwd);
    }

    /* Walk upward from cwd (stopping at $HOME or /) and collect AGENTS.md / CLAUDE.md root-first. */
    rt->project_doc_count = 0;
    char trust_dec[16] = "";
    const char *tkey = fly_runtime_trust_key(rt);
    bool project_denied = (rt->store != nullptr && tkey[0] != '\0' &&
                           fly_store_trust_get(rt->store, tkey, trust_dec) == FLY_OK &&
                           strcmp(trust_dec, "deny") == 0);
    if (real_cwd && !project_denied) {
        const char *home = getenv("HOME");
        char dirs[16][1024];
        int ndirs = 0;
        char cur[1024];
        snprintf(cur, sizeof(cur), "%s", rt->cwd);
        while (ndirs < 16 && cur[0] != '\0' && strcmp(cur, "/") != 0) {
            snprintf(dirs[ndirs++], sizeof(dirs[0]), "%s", cur);
            if (home != nullptr && home[0] != '\0' && strcmp(cur, home) == 0) break;
            char *sl = strrchr(cur, '/');
            if (sl == nullptr || sl == cur) break;
            *sl = '\0';
        }
        fly_buf_t proj;
        fly_buf_init(&proj);
        size_t total_proj = 0;
        static const char *const k_names[] = {
            "AGENTS.md",
            "CLAUDE.md",
            ".fly/AGENTS.md",
            ".claude/AGENTS.md",
            ".codex/AGENTS.md",
            ".opencode/AGENTS.md",
            ".agents/AGENTS.md",
        };
        for (int i = ndirs - 1; i >= 0 && total_proj < 20480u; i--) {
            for (size_t k = 0; k < sizeof(k_names) / sizeof(k_names[0]) && total_proj < 20480u; k++) {
                char fpath[1152];
                snprintf(fpath, sizeof(fpath), "%s/%s", dirs[i], k_names[k]);
                size_t flen = 0;
                size_t cap = 12288u;
                if (cap > 20480u - total_proj) cap = 20480u - total_proj;
                char *content = read_capped_file(fpath, cap, &flen);
                if (content != nullptr && flen > 0) {
                    if (proj.len > 0) (void)fly_buf_append_cstr(&proj, "\n\n---\n\n");
                    (void)fly_buf_append_fmt(&proj, "# %s\n\n", fpath);
                    (void)fly_buf_append(&proj, content, flen);
                    total_proj += flen;
                    rt->project_doc_count++;
                }
                free(content);
            }
        }
        if (proj.len > 0) {
            (void)fly_buf_append_cstr(&out, "\n\n<project_context>\n");
            (void)fly_buf_append(&out, proj.data, proj.len);
            (void)fly_buf_append_cstr(&out, "\n</project_context>");
        }
        fly_buf_free(&proj);
    }

    /* Inject concise active plan items and persistent memories if present. */
    if (rt->store != nullptr && rt->session.id[0] != '\0') {
        fly_plan_item_t *plist = nullptr;
        size_t pcnt = 0;
        if (fly_store_plan_list(rt->store, rt->session.id, &plist, &pcnt) == FLY_OK && pcnt > 0) {
            (void)fly_buf_append_cstr(&out, "\n\n<active_plan>\n");
            for (size_t i = 0; i < pcnt; i++) {
                (void)fly_buf_append_fmt(&out, "%zu. [%s] %s\n", i + 1, plist[i].status, plist[i].title);
            }
            (void)fly_buf_append_cstr(&out, "</active_plan>");
        }
        free(plist);
    }
    if (rt->store != nullptr) {
        fly_memory_record_t *mlist = nullptr;
        size_t mcnt = 0;
        char mscope_buf[96];
        const char *mscope = fly_runtime_memory_scope(rt, mscope_buf, sizeof(mscope_buf));
        if (fly_store_memory_list(rt->store, mscope, 12, &mlist, &mcnt) == FLY_OK && mcnt > 0) {
            (void)fly_buf_append_cstr(&out, "\n\n<memory>\n");
            size_t mbytes = 0;
            for (size_t i = 0; i < mcnt && mbytes < 4096u; i++) {
                const char *mc = mlist[i].content ? mlist[i].content : "";
                size_t ml = strlen(mc);
                if (ml > 512u) ml = 512u;
                (void)fly_buf_append_fmt(&out, "- **%s**: %.*s\n", mlist[i].key, (int)ml, mc);
                mbytes += ml + strlen(mlist[i].key) + 8u;
            }
            (void)fly_buf_append_cstr(&out, "</memory>");
        }
        fly_memory_record_array_free(mlist, mcnt);
    }

    free(rt->system_prompt_buf);
    rt->system_prompt_buf = fly_buf_detach(&out);
    fly_agent_update_system_prompt(&rt->agent, rt->system_prompt_buf);
}

fly_status_t fly_runtime_set_cwd(fly_runtime_t *rt, const char *new_cwd) {
    if (rt == nullptr || new_cwd == nullptr || new_cwd[0] == '\0') return FLY_ERR_INVALID_ARG;
    struct stat st;
    if (stat(new_cwd, &st) != 0 || !S_ISDIR(st.st_mode)) return FLY_ERR_NOT_FOUND;
    char resolved[1024];
    if (realpath(new_cwd, resolved) != nullptr) {
        snprintf(rt->cwd, sizeof(rt->cwd), "%s", resolved);
    } else {
        snprintf(rt->cwd, sizeof(rt->cwd), "%s", new_cwd);
    }
    rt->tool_env.cwd = rt->cwd;
    if (rt->store != nullptr && rt->session.id[0] != '\0') {
        (void)fly_store_session_set_cwd(rt->store, rt->session.id, rt->cwd);
        snprintf(rt->session.cwd, sizeof(rt->session.cwd), "%s", rt->cwd);
    }
    fly_runtime_rebuild_system_prompt(rt);
    return FLY_OK;
}

fly_status_t fly_runtime_replay_session(fly_runtime_t *rt) {
    if (rt == nullptr || rt->store == nullptr || rt->session.id[0] == '\0') return FLY_ERR_INVALID_ARG;
    fly_entry_record_t *entries = nullptr;
    size_t count = 0;
    fly_status_t st = fly_store_build_context_entries(rt->store, rt->session.id, nullptr, &entries, &count);
    if (st != FLY_OK) return st;
    rt->last_context_tokens = 0;

    fly_message_t *msgs = count > 0 ? calloc(count, sizeof(fly_message_t)) : nullptr;
    size_t mlen = 0;
    if (count > 0 && msgs == nullptr) {
        fly_entry_record_array_free(entries, count);
        return FLY_ERR_NO_MEMORY;
    }

    memset(&rt->session_usage, 0, sizeof(rt->session_usage));
    rt->turn_calls = 0;
    rt->compact_count = 0;

    /* Track tool_call IDs emitted by the most recent assistant message so matching tool_results replay cleanly. */
    char pending_tc[32][64];
    size_t pending_tc_n = 0;

    for (size_t i = 0; i < count; i++) {
        const fly_entry_record_t *e = &entries[i];
        if (e->kind == FLY_ENTRY_COMPACTION) rt->compact_count++;
        if (e->role == FLY_ROLE_ASSISTANT) {
            rt->session_usage.input        += e->usage.input;
            rt->session_usage.output       += e->usage.output;
            rt->session_usage.cache_read   += e->usage.cache_read;
            rt->session_usage.cache_write  += e->usage.cache_write;
            rt->session_usage.total_tokens += e->usage.total_tokens;
            rt->session_usage.cost.total   += e->usage.cost.total;
        }
        if (e->kind == FLY_ENTRY_COMPACTION) {
            pending_tc_n = 0;
            if (e->text_body != nullptr && e->text_body[0] != '\0' &&
                fly_message_init_user_text(&msgs[mlen], e->text_body, e->ts_ms) == FLY_OK) {
                mlen++;
            }
            continue;
        }
        if (e->kind != FLY_ENTRY_MESSAGE) continue;
        if (e->role == FLY_ROLE_USER) {
            pending_tc_n = 0;
            if (e->text_body != nullptr && e->text_body[0] != '\0' &&
                fly_message_init_user_text(&msgs[mlen], e->text_body, e->ts_ms) == FLY_OK) {
                mlen++;
            }
        } else if (e->role == FLY_ROLE_ASSISTANT) {
            pending_tc_n = 0;
            if (e->payload != nullptr && e->payload[0] == '[') {
                fly_arena_t pa;
                fly_arena_init(&pa, 4096u);
                fly_json_t *arr = nullptr;
                char jerr[128] = { 0 };
                if (fly_json_parse(&pa, e->payload, strlen(e->payload), &arr, jerr, sizeof(jerr)) == FLY_OK &&
                    arr != nullptr && arr->kind == FLY_JSON_ARRAY && arr->as.array.len > 0) {
                    fly_content_block_t *blks = calloc(arr->as.array.len, sizeof(fly_content_block_t));
                    size_t bl = 0;
                    if (blks != nullptr) {
                        for (size_t bi = 0; bi < arr->as.array.len; bi++) {
                            const fly_json_t *it = arr->as.array.items[bi];
                            if (!it || it->kind != FLY_JSON_OBJECT) continue;
                            const fly_json_t *kv = fly_json_obj_get(it, "k");
                            if (!kv || kv->kind != FLY_JSON_STRING) continue;
                            if (kv->as.string.len == 4 && memcmp(kv->as.string.ptr, "text", 4) == 0) {
                                const fly_json_t *tv = fly_json_obj_get(it, "t");
                                if (tv && tv->kind == FLY_JSON_STRING) {
                                    blks[bl].kind = FLY_CONTENT_TEXT;
                                    blks[bl].as.text.text = fly_heap_strndup(tv->as.string.ptr, tv->as.string.len);
                                    bl++;
                                }
                            } else if (kv->as.string.len == 9 && memcmp(kv->as.string.ptr, "tool_call", 9) == 0) {
                                const fly_json_t *iv = fly_json_obj_get(it, "id");
                                const fly_json_t *nv = fly_json_obj_get(it, "name");
                                const fly_json_t *av = fly_json_obj_get(it, "args");
                                if (iv && iv->kind == FLY_JSON_STRING && nv && nv->kind == FLY_JSON_STRING) {
                                    blks[bl].kind = FLY_CONTENT_TOOL_CALL;
                                    blks[bl].as.tool_call.id = fly_heap_strndup(iv->as.string.ptr, iv->as.string.len);
                                    blks[bl].as.tool_call.name = fly_heap_strndup(nv->as.string.ptr, nv->as.string.len);
                                    blks[bl].as.tool_call.args_json = (av && av->kind == FLY_JSON_STRING)
                                        ? fly_heap_strndup(av->as.string.ptr, av->as.string.len)
                                        : fly_heap_strdup("{}");
                                    if (pending_tc_n < 32u) {
                                        size_t cl = iv->as.string.len < 63u ? iv->as.string.len : 63u;
                                        memcpy(pending_tc[pending_tc_n], iv->as.string.ptr, cl);
                                        pending_tc[pending_tc_n][cl] = '\0';
                                        pending_tc_n++;
                                    }
                                    bl++;
                                }
                            }
                        }
                        if (bl > 0) {
                            msgs[mlen].role = FLY_ROLE_ASSISTANT;
                            msgs[mlen].timestamp_ms = e->ts_ms;
                            msgs[mlen].content = blks;
                            msgs[mlen].content_len = bl;
                            msgs[mlen].stop_reason = e->stop_reason;
                            mlen++;
                            fly_arena_destroy(&pa);
                            continue;
                        }
                        free(blks);
                    }
                }
                fly_arena_destroy(&pa);
            }
            if (e->text_body != nullptr && e->text_body[0] != '\0') {
                fly_content_block_t *blk = calloc(1, sizeof(fly_content_block_t));
                if (blk != nullptr) {
                    blk[0].kind = FLY_CONTENT_TEXT;
                    blk[0].as.text.text = fly_heap_strdup(e->text_body);
                    msgs[mlen].role = FLY_ROLE_ASSISTANT;
                    msgs[mlen].timestamp_ms = e->ts_ms;
                    msgs[mlen].content = blk;
                    msgs[mlen].content_len = 1;
                    msgs[mlen].stop_reason = e->stop_reason;
                    mlen++;
                }
            }
        } else if (e->role == FLY_ROLE_TOOL_RESULT && e->tool_call_id != nullptr && e->tool_name != nullptr) {
            bool matched = false;
            for (size_t ti = 0; ti < pending_tc_n; ti++) {
                if (strcmp(pending_tc[ti], e->tool_call_id) == 0) { matched = true; break; }
            }
            if (!matched) continue; /* Avoid HTTP 400 from orphan tool_result */
            fly_content_block_t *blk = calloc(1, sizeof(fly_content_block_t));
            if (blk != nullptr) {
                blk[0].kind = FLY_CONTENT_TEXT;
                blk[0].as.text.text = fly_heap_strdup(e->text_body != nullptr ? e->text_body : "");
                msgs[mlen].role = FLY_ROLE_TOOL_RESULT;
                msgs[mlen].timestamp_ms = e->ts_ms;
                msgs[mlen].tool_call_id = fly_heap_strdup(e->tool_call_id);
                msgs[mlen].tool_name = fly_heap_strdup(e->tool_name);
                msgs[mlen].is_error = e->is_error;
                msgs[mlen].content = blk;
                msgs[mlen].content_len = 1;
                mlen++;
            }
        }
    }

    st = fly_agent_restore_messages(&rt->agent, msgs, mlen);
    fly_message_array_free(msgs, mlen);
    fly_entry_record_array_free(entries, count);
    return st;
}

const char *fly_runtime_trust_key(const fly_runtime_t *rt) {
    if (rt == nullptr) return "";
    if (rt->workspace.id[0] != '\0' && rt->workspace.root_path[0] != '\0') return rt->workspace.root_path;
    return rt->cwd;
}

const char *fly_runtime_memory_scope(const fly_runtime_t *rt, char *out, size_t cap) {
    if (out == nullptr || cap == 0) return "global";
    if (rt != nullptr && rt->workspace.id[0] != '\0') {
        snprintf(out, cap, "ws:%s", rt->workspace.id);
        return out;
    }
    if (rt != nullptr && rt->cwd[0] != '\0' && strcmp(rt->cwd, "/") != 0) {
        snprintf(out, cap, "%s", rt->cwd);
        return out;
    }
    snprintf(out, cap, "global");
    return out;
}

void fly_runtime_apply_workspace_defaults(fly_runtime_t *rt, const fly_workspace_record_t *ws) {
    if (rt == nullptr || ws == nullptr) return;
    if (ws->model_provider[0] != '\0' || ws->model_id[0] != '\0') {
        if (ws->model_provider[0] != '\0') snprintf(rt->provider_buf, sizeof(rt->provider_buf), "%s", ws->model_provider);
        if (ws->model_id[0] != '\0') snprintf(rt->model_buf, sizeof(rt->model_buf), "%s", ws->model_id);
        const char *api = nullptr;
        rt->agent.config.stream_fn = select_stream_fn(rt->provider_buf, &api);
        rt->agent.config.model.provider = rt->provider_buf;
        rt->agent.config.model.id = rt->model_buf;
        rt->agent.config.model.name = rt->model_buf;
        rt->agent.config.model.api = api;
    }
    if (ws->thinking_level[0] != '\0') {
        rt->agent.config.thinking_level = parse_thinking(ws->thinking_level);
    }
    if (ws->tool_mode[0] != '\0') {
        if (strcmp(ws->tool_mode, "ask") == 0) rt->tool_mode = 1;
        else if (strcmp(ws->tool_mode, "readonly") == 0) rt->tool_mode = 2;
        else if (strcmp(ws->tool_mode, "auto") == 0) rt->tool_mode = 0;
    }
}

fly_status_t fly_runtime_new_session(fly_runtime_t *rt, const char *custom_id, const char *parent_id) {
    fly_session_record_t next = {};
    if (rt->workspace.id[0] != '\0') {
        fly_runtime_apply_workspace_defaults(rt, &rt->workspace);
    }
    fly_status_t st = fly_store_session_create(rt->store, rt->cwd, custom_id, parent_id, &next);
    if (st != FLY_OK) return st;
    if (rt->workspace.id[0] != '\0') {
        (void)fly_store_session_set_workspace(rt->store, next.id, rt->workspace.id);
        snprintf(next.workspace_id, sizeof(next.workspace_id), "%s", rt->workspace.id);
    }
    if (rt->provider_buf[0] || rt->model_buf[0]) {
        (void)fly_store_session_set_model(rt->store, next.id, rt->provider_buf, rt->model_buf);
        snprintf(next.model_provider, sizeof(next.model_provider), "%s", rt->provider_buf);
        snprintf(next.model_id, sizeof(next.model_id), "%s", rt->model_buf);
    }
    if (rt->workspace.id[0] != '\0' && rt->workspace.thinking_level[0] != '\0') {
        (void)fly_store_session_set_thinking(rt->store, next.id, rt->workspace.thinking_level);
        snprintf(next.thinking_level, sizeof(next.thinking_level), "%s", rt->workspace.thinking_level);
    }
    rt->session = next;
    rt->last_entry_id[0] = '\0';
    memset(&rt->session_usage, 0, sizeof(rt->session_usage));
    memset(&rt->turn_usage, 0, sizeof(rt->turn_usage));
    rt->turn_calls = 0;
    rt->last_context_tokens = 0;
    rt->compact_count = 0;
    fly_agent_reset(&rt->agent);
    rt->agent.config.session_id = rt->session.id;
    fly_runtime_rebuild_system_prompt(rt);
    return FLY_OK;
}

fly_status_t fly_runtime_switch_session(fly_runtime_t *rt, const char *session_id) {
    fly_session_record_t target = {};
    fly_status_t st = fly_store_session_get(rt->store, session_id, &target);
    if (st != FLY_OK) return st;
    rt->session = target;
    memset(&rt->workspace, 0, sizeof(rt->workspace));
    if (target.workspace_id[0] != '\0') {
        if (fly_store_workspace_get(rt->store, target.workspace_id, &rt->workspace) == FLY_OK) {
            (void)fly_store_workspace_touch(rt->store, rt->workspace.id);
            if (rt->workspace.tool_mode[0] != '\0') {
                if (strcmp(rt->workspace.tool_mode, "ask") == 0) rt->tool_mode = 1;
                else if (strcmp(rt->workspace.tool_mode, "readonly") == 0) rt->tool_mode = 2;
                else if (strcmp(rt->workspace.tool_mode, "auto") == 0) rt->tool_mode = 0;
            }
        }
    }
    snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", target.leaf_id);
    if (target.cwd[0] != '\0' && strcmp(target.cwd, "/") != 0) {
        struct stat dst;
        if (stat(target.cwd, &dst) == 0 && S_ISDIR(dst.st_mode)) {
            snprintf(rt->cwd, sizeof(rt->cwd), "%s", target.cwd);
            rt->tool_env.cwd = rt->cwd;
        }
    }
    /* Restore session-pinned model/provider (matching saved profile for base_url & key if present). */
    const char *want_prov = target.model_provider[0] ? target.model_provider : rt->workspace.model_provider;
    const char *want_mod  = target.model_id[0] ? target.model_id : rt->workspace.model_id;
    if (want_prov[0] != '\0' || want_mod[0] != '\0') {
        bool matched_prof = false;
        for (size_t pi = 0; pi < rt->profile_count; pi++) {
            const fly_provider_profile_t *pp = &rt->profiles[pi];
            if (want_prov[0] && want_mod[0] &&
                strcmp(pp->api, want_prov) == 0 && strcmp(pp->model, want_mod) == 0) {
                (void)fly_runtime_profile_use(rt, pp->name);
                matched_prof = true;
                break;
            }
        }
        if (!matched_prof) {
            if (want_prov[0]) snprintf(rt->provider_buf, sizeof(rt->provider_buf), "%s", want_prov);
            if (want_mod[0]) snprintf(rt->model_buf, sizeof(rt->model_buf), "%s", want_mod);
            const char *api = nullptr;
            rt->agent.config.stream_fn = select_stream_fn(rt->provider_buf, &api);
            rt->agent.config.model.provider = rt->provider_buf;
            rt->agent.config.model.id = rt->model_buf;
            rt->agent.config.model.name = rt->model_buf;
            rt->agent.config.model.api = api;
        }
    }
    const char *want_think = target.thinking_level[0] ? target.thinking_level : rt->workspace.thinking_level;
    if (want_think[0] != '\0') {
        rt->agent.config.thinking_level = parse_thinking(want_think);
    }
    fly_agent_reset(&rt->agent);
    rt->agent.config.session_id = rt->session.id;
    fly_runtime_rebuild_system_prompt(rt);
    (void)fly_runtime_replay_session(rt);
    return FLY_OK;
}

fly_status_t fly_runtime_fork_session(
    fly_runtime_t *rt,
    const char    *up_to_text,
    size_t         max_entries
) {
    if (rt == nullptr || rt->store == nullptr) return FLY_ERR_INVALID_ARG;
    char parent_id[64];
    char parent_name[256];
    snprintf(parent_id, sizeof(parent_id), "%s", rt->session.id);
    snprintf(parent_name, sizeof(parent_name), "%s", rt->session.name);

    fly_entry_record_t *entries = nullptr;
    size_t count = 0;
    (void)fly_store_build_context_entries(rt->store, parent_id, nullptr, &entries, &count);

    fly_session_record_t child = {};
    fly_status_t st = fly_store_session_create(rt->store, rt->cwd, nullptr, parent_id, &child);
    if (st != FLY_OK) {
        fly_entry_record_array_free(entries, count);
        return st;
    }

    char child_name[256];
    if (parent_name[0] != '\0') snprintf(child_name, sizeof(child_name), "Fork: %.240s", parent_name);
    else snprintf(child_name, sizeof(child_name), "Fork of %.12s", parent_id);
    (void)fly_store_session_set_name(rt->store, child.id, child_name);
    snprintf(child.name, sizeof(child.name), "%s", child_name);
    if (rt->workspace.id[0] != '\0') {
        (void)fly_store_session_set_workspace(rt->store, child.id, rt->workspace.id);
        snprintf(child.workspace_id, sizeof(child.workspace_id), "%s", rt->workspace.id);
    }

    char prev_id[64] = { 0 };
    size_t copied = 0;
    char *clean = fly_store_redact(rt->store, up_to_text); /* saved prompts have their secrets removed */
    for (size_t i = 0; i < count; i++) {
        if (max_entries > 0 && copied >= max_entries) break;
        fly_entry_record_t ne = {};
        snprintf(ne.session_id, sizeof(ne.session_id), "%s", child.id);
        snprintf(ne.parent_id, sizeof(ne.parent_id), "%s", prev_id);
        ne.kind = entries[i].kind;
        ne.ts_ms = entries[i].ts_ms;
        ne.role = entries[i].role;
        ne.is_error = entries[i].is_error;
        ne.stop_reason = entries[i].stop_reason;
        ne.thinking_level = entries[i].thinking_level;
        ne.usage = entries[i].usage;
        ne.tokens_before = entries[i].tokens_before;
        if (entries[i].custom_type) ne.custom_type = fly_heap_strdup(entries[i].custom_type);
        if (entries[i].tool_call_id) ne.tool_call_id = fly_heap_strdup(entries[i].tool_call_id);
        if (entries[i].tool_name) ne.tool_name = fly_heap_strdup(entries[i].tool_name);
        if (entries[i].provider) ne.provider = fly_heap_strdup(entries[i].provider);
        if (entries[i].model) ne.model = fly_heap_strdup(entries[i].model);
        if (entries[i].label) ne.label = fly_heap_strdup(entries[i].label);
        if (entries[i].text_body) ne.text_body = fly_heap_strdup(entries[i].text_body);
        if (entries[i].payload) ne.payload = fly_heap_strdup(entries[i].payload);
        if (fly_store_entry_append(rt->store, &ne) == FLY_OK) {
            snprintf(prev_id, sizeof(prev_id), "%s", ne.id);
            snprintf(child.leaf_id, sizeof(child.leaf_id), "%s", ne.id);
            copied++;
        }
        bool matched = (up_to_text != nullptr && up_to_text[0] != '\0' &&
                        entries[i].text_body != nullptr &&
                        (strcmp(entries[i].text_body, up_to_text) == 0 || (clean != nullptr && strcmp(entries[i].text_body, clean) == 0)));
        fly_entry_record_free(&ne);
        if (matched) break;
    }
    free(clean);
    fly_entry_record_array_free(entries, count);

    rt->session = child;
    snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", child.leaf_id);
    memset(&rt->turn_usage, 0, sizeof(rt->turn_usage));
    rt->turn_calls = 0;
    rt->last_context_tokens = 0;
    fly_agent_reset(&rt->agent);
    rt->agent.config.session_id = rt->session.id;
    fly_runtime_rebuild_system_prompt(rt);
    (void)fly_runtime_replay_session(rt);
    return FLY_OK;
}

fly_status_t fly_runtime_fork_before_text(
    fly_runtime_t *rt,
    const char    *user_text
) {
    if (rt == nullptr || rt->store == nullptr || user_text == nullptr || user_text[0] == '\0') {
        return FLY_ERR_INVALID_ARG;
    }
    fly_entry_record_t *entries = nullptr;
    size_t count = 0;
    if (fly_store_build_context_entries(rt->store, rt->session.id, nullptr, &entries, &count) != FLY_OK) {
        return FLY_ERR_IO;
    }
    size_t match_idx = SIZE_MAX;
    char *clean = fly_store_redact(rt->store, user_text);
    for (size_t i = count; i > 0; i--) {
        size_t idx = i - 1u;
        if (entries[idx].kind == FLY_ENTRY_MESSAGE && entries[idx].role == FLY_ROLE_USER &&
            entries[idx].text_body != nullptr &&
            (strcmp(entries[idx].text_body, user_text) == 0 || (clean != nullptr && strcmp(entries[idx].text_body, clean) == 0))) {
            match_idx = idx;
            break;
        }
    }
    free(clean);
    fly_entry_record_array_free(entries, count);
    if (match_idx == SIZE_MAX) return FLY_ERR_NOT_FOUND;
    if (match_idx == 0) {
        char parent_id[64];
        snprintf(parent_id, sizeof(parent_id), "%s", rt->session.id);
        return fly_runtime_new_session(rt, nullptr, parent_id);
    }
    return fly_runtime_fork_session(rt, nullptr, match_idx);
}

void fly_runtime_context_stats(const fly_runtime_t *rt, fly_context_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!rt) return;
    out->context_window = rt->agent.config.model.context_window > 0 ? rt->agent.config.model.context_window : 200000u;

    /* Break down system_prompt_buf sections: base vs <project_context> vs <active_plan>/<memory>. */
    if (rt->system_prompt_buf && rt->system_prompt_buf[0]) {
        const char *sp = rt->system_prompt_buf;
        size_t sl = strlen(sp);
        const char *pc = strstr(sp, "<project_context>");
        const char *pce = pc ? strstr(pc, "</project_context>") : nullptr;
        const char *ap = strstr(sp, "<active_plan>");
        const char *ape = ap ? strstr(ap, "</active_plan>") : nullptr;
        const char *mm = strstr(sp, "<memory>");
        const char *mme = mm ? strstr(mm, "</memory>") : nullptr;
        size_t proj_b = (pc && pce && pce > pc) ? (size_t)(pce - pc + 18) : 0;
        size_t pm_b = ((ap && ape && ape > ap) ? (size_t)(ape - ap + 14) : 0) +
                      ((mm && mme && mme > mm) ? (size_t)(mme - mm + 9) : 0);
        size_t base_b = (sl > proj_b + pm_b) ? (sl - proj_b - pm_b) : 0;
        out->system_tokens = fly_estimate_text_tokens(sp, base_b);
        if (proj_b > 0) out->project_doc_tokens = fly_estimate_text_tokens(pc, proj_b);
        if (pm_b > 0) out->plan_memory_tokens = (pm_b + 3u) / 4u;
    }

    for (size_t i = 0; i < rt->agent.messages_len; i++) {
        const fly_message_t *m = &rt->agent.messages[i];
        if (m->role == FLY_ROLE_SYSTEM) continue;
        for (size_t c = 0; c < m->content_len; c++) {
            const fly_content_block_t *b = &m->content[c];
            if (b->kind == FLY_CONTENT_TEXT && b->as.text.text != nullptr) {
                uint64_t tok = fly_estimate_text_tokens(b->as.text.text, strlen(b->as.text.text));
                if (m->role == FLY_ROLE_USER) out->user_tokens += tok;
                else if (m->role == FLY_ROLE_ASSISTANT) out->assistant_tokens += tok;
                else if (m->role == FLY_ROLE_TOOL_RESULT) out->tool_tokens += tok;
            } else if (b->kind == FLY_CONTENT_TOOL_CALL && b->as.tool_call.args_json != nullptr) {
                out->tool_tokens += fly_estimate_text_tokens(b->as.tool_call.args_json, strlen(b->as.tool_call.args_json));
            } else if (b->kind == FLY_CONTENT_IMAGE) {
                out->image_tokens += 1200u;
            }
        }
    }
    out->total_tokens = out->system_tokens + out->project_doc_tokens + out->plan_memory_tokens +
                        out->user_tokens + out->assistant_tokens + out->tool_tokens + out->image_tokens;
}

static uint64_t estimate_message_context_tokens(const fly_message_t *m) {
    uint64_t total = 0;
    for (size_t c = 0; c < m->content_len; c++) {
        const fly_content_block_t *b = &m->content[c];
        if (b->kind == FLY_CONTENT_TEXT && b->as.text.text != nullptr) {
            total += fly_estimate_text_tokens(b->as.text.text, strlen(b->as.text.text));
        } else if (b->kind == FLY_CONTENT_THINKING && b->as.thinking.thinking != nullptr) {
            total += fly_estimate_text_tokens(b->as.thinking.thinking, strlen(b->as.thinking.thinking));
        } else if (b->kind == FLY_CONTENT_TOOL_CALL && b->as.tool_call.args_json != nullptr) {
            total += fly_estimate_text_tokens(b->as.tool_call.args_json, strlen(b->as.tool_call.args_json));
        } else if (b->kind == FLY_CONTENT_IMAGE) {
            total += 1200u; /* rough multimodal image token estimate */
        }
    }
    /* Tool declarations ride on system messages and count against the window like any other input. */
    for (size_t a = 0; a < m->tools_added_len; a++) {
        const fly_tool_decl_t *d = &m->tools_added[a];
        size_t n = 8u; /* JSON wrapper */
        if (d->name != nullptr) n += strlen(d->name);
        if (d->description != nullptr) n += strlen(d->description);
        if (d->parameters_json != nullptr) n += strlen(d->parameters_json);
        total += fly_estimate_text_tokens("", n);
    }
    return total;
}

uint64_t fly_runtime_estimate_context_tokens(const fly_runtime_t *rt) {
    if (rt == nullptr) return 0;
    uint64_t total = 0;
    for (size_t i = 0; i < rt->agent.messages_len; i++) {
        total += estimate_message_context_tokens(&rt->agent.messages[i]);
    }
    return total;
}

/* Context size for the next call: the provider-reported size of the last reply plus an
 * estimate of everything appended since, or the local estimate when no report exists. */
uint64_t fly_runtime_context_tokens(const fly_runtime_t *rt) {
    if (rt == nullptr) return 0;
    uint64_t estimate = fly_runtime_estimate_context_tokens(rt);
    if (rt->last_context_tokens == 0) return estimate;
    size_t i = rt->agent.messages_len;
    while (i > 0 && rt->agent.messages[i - 1].role != FLY_ROLE_ASSISTANT) i--;
    uint64_t delta = 0;
    for (size_t k = i; k < rt->agent.messages_len; k++) {
        delta += estimate_message_context_tokens(&rt->agent.messages[k]);
    }
    return rt->last_context_tokens + delta;
}

static uint32_t runtime_context_window(const fly_runtime_t *rt) {
    return rt->agent.config.model.context_window > 0 ? rt->agent.config.model.context_window : 200000u;
}

/* Room kept for the reply and estimator error before compaction triggers. */
static uint64_t runtime_context_reserve(const fly_runtime_t *rt) {
    uint32_t win = runtime_context_window(rt);
    uint32_t out = rt->agent.config.model.max_tokens > 0 ? rt->agent.config.model.max_tokens : 8192u;
    uint64_t reserve = (uint64_t)out + (uint64_t)(win / 16u);
    if (reserve > (uint64_t)win / 2u) reserve = (uint64_t)win / 2u;
    return reserve;
}

static bool runtime_context_would_overflow(const fly_runtime_t *rt) {
    uint64_t ctx = fly_runtime_context_tokens(rt);
    uint64_t win = (uint64_t)runtime_context_window(rt);
    return ctx + runtime_context_reserve(rt) >= win;
}

static bool rt_prepare_context(void *ctx, bool force) {
    fly_runtime_t *rt = (fly_runtime_t *)ctx;
    if (rt == nullptr || rt->compacting) return false;
    if (!force && !runtime_context_would_overflow(rt)) return false;
    rt->compacting = true;
    fly_status_t st = fly_runtime_compact(rt, nullptr, 16000u, nullptr);
    rt->compacting = false;
    return st == FLY_OK;
}

void fly_runtime_format_meter(const fly_runtime_t *rt, char *out, size_t cap) {
    if (out == nullptr || cap == 0) return;
    out[0] = '\0';
    if (rt == nullptr) return;
    uint32_t call = rt->turn_calls + 1u;
    uint64_t ctx = fly_runtime_context_tokens(rt);
    uint64_t win = (uint64_t)runtime_context_window(rt);
    uint32_t pct = win > 0 ? (uint32_t)((ctx * 100u) / win) : 0u;
    uint64_t elapsed_ms = 0;
    if (rt->prompt_started_ms > 0) {
        uint64_t now = fly_now_ms();
        if (now > rt->prompt_started_ms) elapsed_ms = now - rt->prompt_started_ms;
    }
    const fly_usage_t *turn = &rt->turn_usage;
    const fly_usage_t *u = &rt->session_usage;
    char cost[96];
    cost[0] = '\0';
    if (turn->cost.total > 0.0 || u->cost.total > 0.0) {
        snprintf(cost, sizeof(cost), " · turn $%.4f · session $%.4f", turn->cost.total, u->cost.total);
    }
    snprintf(out, cap,
             "[meter] call %u · context %llu/%llu (%u%%) · turn in %llu (cache %llu) out %llu%s · "
             "session in %llu out %llu · %.1fs",
             call, (unsigned long long)ctx, (unsigned long long)win, pct,
             (unsigned long long)turn->input, (unsigned long long)turn->cache_read,
             (unsigned long long)turn->output, cost,
             (unsigned long long)u->input, (unsigned long long)u->output,
             (double)elapsed_ms / 1000.0);
}

static int compact_sink_cb(const fly_assistant_event_t *ev, void *sink_ctx) {
    fly_buf_t *acc = (fly_buf_t *)sink_ctx;
    if (ev->kind == FLY_AEV_TEXT_DELTA && ev->delta != nullptr && acc->len < 8192u) {
        (void)fly_buf_append_cstr(acc, ev->delta);
    }
    return 0;
}

void fly_runtime_resolve_aux(
    const fly_runtime_t *rt,
    const char         **out_provider,
    const char         **out_model,
    const char         **out_base_url,
    const char         **out_api_key
) {
    const char *prof_aux = nullptr;
    if (rt != nullptr && rt->active_profile[0] != '\0') {
        for (size_t i = 0; i < rt->profile_count; i++) {
            if (strcmp(rt->profiles[i].name, rt->active_profile) == 0 &&
                rt->profiles[i].aux_model[0] != '\0') {
                prof_aux = rt->profiles[i].aux_model;
                break;
            }
        }
    }
    bool has_global_aux = (rt != nullptr && rt->aux_model_buf[0] != '\0');
    const char *p = (has_global_aux && rt->aux_provider_buf[0] != '\0' && !prof_aux)
                        ? rt->aux_provider_buf : (rt ? rt->provider_buf : "");
    const char *m = prof_aux ? prof_aux : (has_global_aux ? rt->aux_model_buf : (rt ? rt->model_buf : ""));
    const char *u = (has_global_aux && rt->aux_base_url_buf[0] != '\0' && !prof_aux)
                        ? rt->aux_base_url_buf : (rt ? rt->base_url_buf : "");
    const char *k = (has_global_aux && rt->aux_api_key != nullptr && rt->aux_api_key[0] != '\0' && !prof_aux)
                        ? rt->aux_api_key : (rt ? rt->api_key : nullptr);
    if (out_provider) *out_provider = p;
    if (out_model)    *out_model = m;
    if (out_base_url) *out_base_url = u;
    if (out_api_key)  *out_api_key = k;
}

fly_status_t fly_runtime_compact(
    fly_runtime_t *rt,
    const char    *custom_instructions,
    uint64_t       keep_recent_tokens,
    char         **out_summary
) {
    if (out_summary != nullptr) *out_summary = nullptr;
    if (rt == nullptr) return FLY_ERR_INVALID_ARG;
    if (keep_recent_tokens == 0) keep_recent_tokens = 12000u;

    /* Find first non-system message index. */
    size_t start = 0;
    while (start < rt->agent.messages_len && rt->agent.messages[start].role == FLY_ROLE_SYSTEM) {
        start++;
    }
    size_t avail = (rt->agent.messages_len > start) ? (rt->agent.messages_len - start) : 0;
    if (avail < 2) return FLY_ERR_NOT_FOUND;

    uint64_t tokens_before = fly_runtime_estimate_context_tokens(rt);
    size_t rel_cut = fly_compaction_find_cut_index(rt->agent.messages + start, avail, keep_recent_tokens);
    /* Force compacting at least the older half on explicit/small-context compaction. */
    if (rel_cut == 0) rel_cut = avail / 2;
    size_t cut = start + rel_cut;
    /* Keep tool-call groups intact: never start the kept slice on a tool result. */
    while (cut > start && cut < rt->agent.messages_len &&
           rt->agent.messages[cut].role == FLY_ROLE_TOOL_RESULT) {
        cut--;
    }
    if (cut <= start) return FLY_ERR_NOT_FOUND;

    /* Collect excerpt + file ops from older slice. */
    fly_file_ops_t fops;
    fly_compaction_extract_file_ops(rt->agent.messages + start, cut - start, &fops);

    fly_buf_t excerpt;
    fly_buf_init(&excerpt);
    for (size_t i = start; i < cut && excerpt.len < 24000u; i++) {
        const fly_message_t *m = &rt->agent.messages[i];
        const char *role = (m->role == FLY_ROLE_USER) ? "User" : ((m->role == FLY_ROLE_ASSISTANT) ? "Assistant" : "Tool");
        for (size_t c = 0; c < m->content_len && excerpt.len < 24000u; c++) {
            if (m->content[c].kind == FLY_CONTENT_TEXT && m->content[c].as.text.text != nullptr) {
                (void)fly_buf_append_fmt(&excerpt, "%s: ", role);
                size_t tl = strlen(m->content[c].as.text.text);
                if (tl > 1200u) tl = 1200u;
                while (tl > 0 && ((unsigned char)m->content[c].as.text.text[tl] & 0xC0u) == 0x80u) tl--;
                (void)fly_buf_append(&excerpt, m->content[c].as.text.text, tl);
                (void)fly_buf_append_ch(&excerpt, '\n');
            }
        }
    }

    fly_buf_t summary;
    fly_buf_init(&summary);
    bool used_llm = false;
    bool has_auth = false;
    const char *c_prov = nullptr, *c_model = nullptr, *c_url = nullptr, *c_key = nullptr;
    fly_runtime_resolve_aux(rt, &c_prov, &c_model, &c_url, &c_key);
    has_auth = (c_key != nullptr && c_key[0] != '\0') || (c_url != nullptr && c_url[0] != '\0');
    if (has_auth && excerpt.len > 0) {
        const char *api = nullptr;
        fly_stream_fn sfn = select_stream_fn(c_prov, &api);
        if (sfn != nullptr) {
            fly_model_t model = {
                .id = c_model,
                .name = c_model,
                .api = api,
                .provider = c_prov,
                .base_url = c_url != nullptr ? c_url : "",
                .reasoning = false,
                .context_window = rt->agent.config.model.context_window,
                .max_tokens = 1024u,
            };
            fly_buf_t sys;
            fly_buf_init(&sys);
            (void)fly_buf_append_cstr(&sys,
                "Summarize the conversation so far concisely so work can continue seamlessly. "
                "Preserve key decisions, goals, code changes, bugs, file paths, and open tasks.");
            if (custom_instructions != nullptr && custom_instructions[0] != '\0') {
                (void)fly_buf_append_fmt(&sys, " Focus on: %s", custom_instructions);
            }
            fly_message_t cmsgs[2] = {};
            fly_content_block_t sb = { .kind = FLY_CONTENT_TEXT, .as.text.text = sys.data };
            fly_content_block_t ub = { .kind = FLY_CONTENT_TEXT, .as.text.text = excerpt.data };
            cmsgs[0].role = FLY_ROLE_SYSTEM; cmsgs[0].content = &sb; cmsgs[0].content_len = 1;
            cmsgs[1].role = FLY_ROLE_USER;   cmsgs[1].content = &ub; cmsgs[1].content_len = 1;
            fly_transcript_t tr = { .messages = cmsgs, .messages_len = 2 };
            fly_stream_opts_t sopts = {
                .api_key = c_key,
                .session_id = rt->session.id,
                .thinking_level = FLY_THINKING_OFF,
                .max_retry_delay_ms = 2000u,
            };
            fly_provider_runtime_t prt = rt->prov_rt;
            prt.max_retries = 1u;
            if (sfn(&model, &tr, &sopts, &rt->agent.cancel, compact_sink_cb, &summary, &prt) == FLY_OK && summary.len > 0) {
                used_llm = true;
            }
            fly_buf_free(&sys);
        }
    }

    if (fly_cancel_is_cancelled(&rt->agent.cancel)) {
        fly_buf_free(&summary);
        fly_buf_free(&excerpt);
        fly_file_ops_free(&fops);
        return FLY_ERR_ABORTED;
    }

    if (!used_llm) {
        fly_buf_reset(&summary);
        (void)fly_buf_append_fmt(&summary, "[Compacted %zu earlier messages (~%llu tokens)]\n",
                                 cut - start, (unsigned long long)tokens_before);
        if (excerpt.len > 0) {
            size_t take = excerpt.len > 1600u ? 1600u : excerpt.len;
            while (take > 0 && ((unsigned char)excerpt.data[take] & 0xC0u) == 0x80u) take--;
            (void)fly_buf_append(&summary, excerpt.data, take);
        }
    } else {
        fly_buf_t hdr;
        fly_buf_init(&hdr);
        (void)fly_buf_append_fmt(&hdr, "[Compacted Context Summary — %zu earlier messages]\n\n", cut - start);
        (void)fly_buf_append(&hdr, summary.data, summary.len);
        fly_buf_free(&summary);
        summary = hdr;
    }

    if (fops.modified_len > 0 || fops.read_len > 0) {
        (void)fly_buf_append_cstr(&summary, "\n\nFiles touched:");
        for (size_t i = 0; i < fops.modified_len; i++) {
            (void)fly_buf_append_fmt(&summary, "\n- modified: %s", fops.modified_files[i]);
        }
        for (size_t i = 0; i < fops.read_len; i++) {
            (void)fly_buf_append_fmt(&summary, "\n- read: %s", fops.read_files[i]);
        }
    }
    fly_file_ops_free(&fops);
    fly_buf_free(&excerpt);

    /* Persist compaction entry into SQLite (store_sqlite respects latest FLY_ENTRY_COMPACTION). */
    if (rt->store != nullptr && rt->session.id[0] != '\0') {
        fly_entry_record_t ce = {};
        snprintf(ce.session_id, sizeof(ce.session_id), "%s", rt->session.id);
        snprintf(ce.parent_id, sizeof(ce.parent_id), "%s", rt->last_entry_id);
        ce.kind = FLY_ENTRY_COMPACTION;
        ce.ts_ms = fly_now_ms();
        ce.tokens_before = tokens_before;
        ce.text_body = rt_storable(rt, summary.data != nullptr ? summary.data : "");
        if (fly_store_entry_append(rt->store, &ce) == FLY_OK) {
            snprintf(rt->last_entry_id, sizeof(rt->last_entry_id), "%s", ce.id);
            snprintf(rt->session.leaf_id, sizeof(rt->session.leaf_id), "%s", ce.id);
        }
        fly_entry_record_free(&ce);
    }

    /* Rebuild agent->messages: [summary_user_msg, ...kept_recent_msgs] (restore prepends system_prompt). */
    size_t keep_n = rt->agent.messages_len - cut;
    size_t new_n = 1u + keep_n;
    fly_message_t *new_msgs = calloc(new_n, sizeof(fly_message_t));
    if (new_msgs != nullptr) {
        (void)fly_message_init_user_text(&new_msgs[0], summary.data != nullptr ? summary.data : "", fly_now_ms());
        for (size_t i = 0; i < keep_n; i++) {
            (void)fly_message_clone(&new_msgs[1u + i], &rt->agent.messages[cut + i]);
        }
        (void)fly_agent_replace_messages(&rt->agent, new_msgs, new_n);
        fly_message_array_free(new_msgs, new_n);
    }
    rt->last_context_tokens = 0;
    rt->compact_count++;

    if (out_summary != nullptr) {
        *out_summary = fly_buf_detach(&summary);
    } else {
        fly_buf_free(&summary);
    }
    return FLY_OK;
}

fly_status_t fly_runtime_run_prompt_with_images(
    fly_runtime_t                *rt,
    const char                   *text,
    const fly_image_attachment_t *images,
    size_t                        image_count
) {
    free(rt->last_assistant_text);
    rt->last_assistant_text = nullptr;

    /* Dispatch registered extension slash commands (e.g. /hello) without hitting the LLM. */
    if (image_count == 0 && text != nullptr && text[0] == '/' && rt->ext_state != nullptr) {
        const char *sp = strchr(text + 1, ' ');
        size_t nlen = sp != nullptr ? (size_t)(sp - (text + 1)) : strlen(text + 1);
        char cname[128];
        if (nlen > 0 && nlen < sizeof(cname)) {
            memcpy(cname, text + 1, nlen);
            cname[nlen] = '\0';
            const fly_command_def_t *cmd = fly_host_find_command(rt->ext_state, cname);
            if (cmd != nullptr) {
                const char *args = sp != nullptr ? sp + 1 : "";
                while (*args == ' ') ++args;
                fly_buf_t out;
                fly_buf_init(&out);
                fly_status_t cs = cmd->handler(args, cmd->user_ctx, &out);
                rt->last_assistant_text = fly_buf_detach(&out);
                if (rt->opts.mode == FLY_MODE_JSON || rt->opts.mode == FLY_MODE_RPC) {
                    fly_json_write_agent_settled(stdout, false);
                }
                return cs;
            }
        }
    }

    /* Context compaction is checked before every model call (see rt_prepare_context), including
     * mid-turn tool loops, because the new prompt and tool results are appended after this point. */

    /* Run optional [verify] cmd stop-hook once after a turn that edited/wrote files. */
    rt->turn_modified_files = false;
    fly_status_t st;
    if (image_count > 0 && images != nullptr) {
        fly_message_t msg = {};
        msg.role = FLY_ROLE_USER;
        msg.timestamp_ms = fly_now_ms();
        size_t total_blks = 1u + image_count;
        msg.content = calloc(total_blks, sizeof(fly_content_block_t));
        if (msg.content == nullptr) return FLY_ERR_NO_MEMORY;
        msg.content_len = total_blks;
        msg.content[0].kind = FLY_CONTENT_TEXT;
        msg.content[0].as.text.text = fly_heap_strdup(text != nullptr ? text : "");
        for (size_t i = 0; i < image_count; i++) {
            msg.content[1u + i].kind = FLY_CONTENT_IMAGE;
            msg.content[1u + i].as.image.mime_type = fly_heap_strdup(images[i].mime_type != nullptr ? images[i].mime_type : "image/png");
            msg.content[1u + i].as.image.data_base64 = fly_heap_strdup(images[i].data_base64 != nullptr ? images[i].data_base64 : "");
        }
        st = fly_agent_prompt_message(&rt->agent, &msg);
        fly_message_free(&msg);
    } else {
        st = fly_agent_prompt_text(&rt->agent, text);
    }
    if (st == FLY_OK && rt->turn_modified_files && !fly_cancel_is_cancelled(&rt->agent.cancel) &&
        fly_toml_get_bool(&rt->config, "verify.enabled", true)) {
        const char *vcmd = fly_toml_get_str(&rt->config, "verify.cmd", "");
        if (vcmd && vcmd[0] != '\0') {
            char full_cmd[2048];
            char sq_cwd[1280];
            size_t si = 0;
            for (const char *p = rt->cwd; *p && si + 5 < sizeof(sq_cwd); p++) {
                if (*p == '\'') {
                    memcpy(sq_cwd + si, "'\\''", 4);
                    si += 4;
                } else {
                    sq_cwd[si++] = *p;
                }
            }
            sq_cwd[si] = '\0';
            snprintf(full_cmd, sizeof(full_cmd), "cd '%s' && (%s) 2>&1", sq_cwd, vcmd);
            FILE *pf = popen(full_cmd, "r");
            fly_buf_t vout;
            fly_buf_init(&vout);
            int vrc = -1;
            if (pf) {
                char chunk[512];
                while (vout.len < 4000u) {
                    size_t got = fread(chunk, 1, sizeof(chunk), pf);
                    if (got == 0) break;
                    (void)fly_buf_append(&vout, chunk, got);
                }
                vrc = pclose(pf);
            }
            bool vok = (vrc == 0);
            if (vok) {
                FLY_LOGI("verify", "passed: %s", vcmd);
            } else {
                FLY_LOGW("verify", "failed (rc=%d): %s", vrc, vcmd);
            }
            if (!vok && fly_toml_get_bool(&rt->config, "verify.auto_fix", false)) {
                fly_buf_t fix_prompt;
                fly_buf_init(&fix_prompt);
                (void)fly_buf_append_fmt(&fix_prompt,
                    "The configured verification command `%s` failed (exit %d). "
                    "Fix the issue based on this output:\n```\n%s\n```",
                    vcmd, vrc, vout.data ? vout.data : "");
                rt->turn_modified_files = false;
                st = fly_agent_prompt_text(&rt->agent, fix_prompt.data ? fix_prompt.data : "");
                fly_buf_free(&fix_prompt);
            } else {
                fly_buf_t note;
                fly_buf_init(&note);
                if (rt->last_assistant_text && rt->last_assistant_text[0]) {
                    (void)fly_buf_append_fmt(&note, "%s\n\n", rt->last_assistant_text);
                }
                (void)fly_buf_append_fmt(&note, "---\n**Verify (`%s`):** %s", vcmd, vok ? "passed" : "failed");
                if (!vok && vout.len > 0 && vout.data) {
                    (void)fly_buf_append_fmt(&note, "\n```\n%.*s\n```",
                                             (int)(vout.len > 1200u ? 1200u : vout.len), vout.data);
                }
                free(rt->last_assistant_text);
                rt->last_assistant_text = fly_buf_detach(&note);
            }
            fly_buf_free(&vout);
        }
    }
    if (rt->opts.mode == FLY_MODE_JSON || rt->opts.mode == FLY_MODE_RPC) {
        fly_json_write_agent_settled(stdout, fly_cancel_is_cancelled(&rt->agent.cancel));
    }
    return st;
}

fly_status_t fly_runtime_run_prompt(fly_runtime_t *rt, const char *text) {
    return fly_runtime_run_prompt_with_images(rt, text, nullptr, 0);
}

/* ------------------------------------------------------------------------- */
/* Session title summarization helpers (pure C23, provider-agnostic).        */
/* ------------------------------------------------------------------------- */

static bool is_ws_ascii(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

static bool is_title_trim_ch(unsigned char c) {
    return is_ws_ascii(c) || c == '"' || c == '\'' || c == '`' || c == '#' || c == '*';
}

static size_t utf8_clamp_cp_bytes(const char *s, size_t len, size_t max_bytes, size_t max_cps) {
    size_t i = 0;
    size_t cps = 0;
    while (i < len && cps < max_cps) {
        unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if ((c & 0xE0u) == 0xC0u) step = 2;
        else if ((c & 0xF0u) == 0xE0u) step = 3;
        else if ((c & 0xF8u) == 0xF0u) step = 4;
        if (i + step > len || i + step > max_bytes) break;
        i += step;
        cps++;
    }
    return i;
}

static bool starts_with_ci(const char *s, const char *prefix) {
    while (*prefix != '\0') {
        unsigned char a = (unsigned char)*s++;
        unsigned char b = (unsigned char)*prefix++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

fly_status_t fly_title_sanitize(const char *raw, char *out, size_t out_cap) {
    if (raw == nullptr || out == nullptr || out_cap < 4) return FLY_ERR_INVALID_ARG;
    out[0] = '\0';

    /* Find first non-empty line, collapsing whitespace and trimming quotes/markdown. */
    const char *p = raw;
    char tmp[512];
    size_t tlen = 0;

    while (*p != '\0') {
        while (*p != '\0' && is_title_trim_ch((unsigned char)*p)) p++;
        if (*p == '\0') break;

        tlen = 0;
        bool prev_space = false;
        while (*p != '\0' && *p != '\n' && *p != '\r') {
            unsigned char c = (unsigned char)*p++;
            if (is_ws_ascii(c)) {
                if (tlen > 0 && !prev_space && tlen + 1 < sizeof(tmp)) {
                    tmp[tlen++] = ' ';
                    prev_space = true;
                }
            } else if (c == '*' || c == '`') {
                continue;
            } else if (c < 0x20u) {
                continue;
            } else {
                if (tlen + 1 < sizeof(tmp)) {
                    tmp[tlen++] = (char)c;
                    prev_space = false;
                }
            }
        }
        tmp[tlen] = '\0';

        /* Trim trailing quotes, whitespace, and sentence punctuation. */
        while (tlen > 0) {
            unsigned char c = (unsigned char)tmp[tlen - 1];
            if (is_title_trim_ch(c) || c == '.' || c == ':' || c == ';') {
                tmp[--tlen] = '\0';
            } else {
                break;
            }
        }

        if (tlen > 0) break;
    }

    if (tlen == 0) return FLY_ERR_NOT_FOUND;

    const char *start = tmp;
    if (starts_with_ci(start, "title:")) {
        start += 6;
        while (*start != '\0' && is_title_trim_ch((unsigned char)*start)) start++;
    } else if (starts_with_ci(start, "session title:")) {
        start += 14;
        while (*start != '\0' && is_title_trim_ch((unsigned char)*start)) start++;
    }
    size_t slen = strlen(start);
    while (slen > 0) {
        unsigned char c = (unsigned char)start[slen - 1];
        if (is_title_trim_ch(c) || c == '.' || c == ':' || c == ';') slen--;
        else break;
    }
    if (slen == 0) return FLY_ERR_NOT_FOUND;

    size_t keep = utf8_clamp_cp_bytes(start, slen, out_cap - 1, 56u);
    if (keep < slen) {
        /* Prefer breaking on a word boundary if reasonably far along. */
        size_t ws = keep;
        while (ws > keep / 2 && start[ws] != ' ') ws--;
        if (start[ws] == ' ' && ws > 0) keep = ws;
    }
    memcpy(out, start, keep);
    out[keep] = '\0';
    return keep > 0 ? FLY_OK : FLY_ERR_NOT_FOUND;
}

static int title_sink_cb(const fly_assistant_event_t *ev, void *sink_ctx) {
    fly_buf_t *acc = (fly_buf_t *)sink_ctx;
    if (ev->kind == FLY_AEV_TEXT_DELTA && ev->delta != nullptr) {
        size_t dlen = strlen(ev->delta);
        if (acc->len < 512u) {
            size_t take = (acc->len + dlen <= 512u) ? dlen : (512u - acc->len);
            (void)fly_buf_append(acc, ev->delta, take);
        }
    }
    return 0;
}

typedef struct models_fetch_ctx {
    fly_http_response_t resp;
    fly_buf_t           body;
} models_fetch_ctx_t;

static int models_resp_cb(const fly_http_response_t *resp, void *ctx) {
    models_fetch_ctx_t *mc = (models_fetch_ctx_t *)ctx;
    if (resp && mc) mc->resp = *resp;
    return 0;
}

static int models_chunk_cb(const char *data, size_t len, void *ctx) {
    models_fetch_ctx_t *mc = (models_fetch_ctx_t *)ctx;
    if (mc->body.len + len > 2u * 1024u * 1024u) return -1;
    return fly_buf_append(&mc->body, data, len) == FLY_OK ? 0 : -1;
}

fly_status_t fly_runtime_fetch_models(fly_runtime_t *rt, char ***out_models, size_t *out_count) {
    if (out_models) *out_models = nullptr;
    if (out_count) *out_count = 0;
    if (rt == nullptr || out_models == nullptr || out_count == nullptr) return FLY_ERR_INVALID_ARG;

    char url[1200];
    bool is_anthropic = (strcmp(rt->provider_buf, "anthropic") == 0);
    if (rt->base_url_buf[0] != '\0') {
        size_t bl = strlen(rt->base_url_buf);
        while (bl > 0 && rt->base_url_buf[bl - 1] == '/') bl--;
        if (bl >= 3 && memcmp(rt->base_url_buf + bl - 3, "/v1", 3) == 0) {
            snprintf(url, sizeof(url), "%.*s/models", (int)bl, rt->base_url_buf);
        } else {
            snprintf(url, sizeof(url), "%.*s/v1/models", (int)bl, rt->base_url_buf);
        }
    } else if (is_anthropic) {
        snprintf(url, sizeof(url), "https://api.anthropic.com/v1/models");
    } else {
        snprintf(url, sizeof(url), "https://api.openai.com/v1/models");
    }

    fly_http_header_t hdrs[4];
    size_t nh = 0;
    char auth_hdr[512];
    if (rt->api_key != nullptr && rt->api_key[0] != '\0') {
        if (is_anthropic) {
            hdrs[nh++] = (fly_http_header_t){ "x-api-key", rt->api_key };
            hdrs[nh++] = (fly_http_header_t){ "anthropic-version", "2023-06-01" };
        } else {
            snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", rt->api_key);
            hdrs[nh++] = (fly_http_header_t){ "authorization", auth_hdr };
        }
    }
    if (strncmp(url, "https://", 8) == 0 && rt->prov_rt.ensure_tls != nullptr) {
        (void)rt->prov_rt.ensure_tls(rt->prov_rt.ensure_tls_ctx);
    }

    fly_http_request_t req = {
        .method = "GET",
        .url = url,
        .headers = hdrs,
        .headers_len = nh,
        .connect_timeout_ms = 8000u,
        .read_timeout_ms = 12000u,
    };
    models_fetch_ctx_t mc = { 0 };
    fly_buf_init(&mc.body);
    char err[256] = { 0 };
    FLY_LOGI("models", "GET %s auth=%s", url, (rt->api_key && rt->api_key[0]) ? "yes" : "no");
    fly_status_t st = fly_http_request_stream(
        rt->prov_rt.tls_ctx, &req, nullptr, models_resp_cb, models_chunk_cb, &mc, err, sizeof(err));
    if (st != FLY_OK || mc.resp.status >= 400 || mc.body.len == 0) {
        if (mc.resp.status >= 400) {
            FLY_LOGW("models", "HTTP %d from %s: %.160s",
                     mc.resp.status, url, mc.body.data ? mc.body.data : "(empty)");
            fly_buf_free(&mc.body);
            return FLY_ERR_IO;
        }
        FLY_LOGW("models", "failed status=%s bytes=%zu err=%s", fly_status_str(st), mc.body.len, err[0] ? err : "(none)");
        fly_buf_free(&mc.body);
        return st != FLY_OK ? st : FLY_ERR_NOT_FOUND;
    }

    fly_arena_t pa;
    fly_arena_init(&pa, 8192u);
    fly_json_t *root = nullptr;
    char jerr[128] = { 0 };
    if (fly_json_parse(&pa, mc.body.data, mc.body.len, &root, jerr, sizeof(jerr)) != FLY_OK || root == nullptr) {
        fly_arena_destroy(&pa);
        fly_buf_free(&mc.body);
        return FLY_ERR_PARSE;
    }
    const fly_json_t *arr = nullptr;
    if (root->kind == FLY_JSON_OBJECT) {
        arr = fly_json_obj_get(root, "data");
        if (arr == nullptr || arr->kind != FLY_JSON_ARRAY) {
            arr = fly_json_obj_get(root, "models");
        }
    } else {
        arr = root;
    }
    if (arr == nullptr || arr->kind != FLY_JSON_ARRAY) {
        fly_arena_destroy(&pa);
        fly_buf_free(&mc.body);
        return FLY_ERR_NOT_FOUND;
    }
    size_t max_n = arr->as.array.len < 200u ? arr->as.array.len : 200u;
    char **list = calloc(max_n > 0 ? max_n : 1u, sizeof(char *));
    size_t n = 0;
    if (list != nullptr) {
        /* Two passes so loaded models (e.g. Unsloth Studio "loaded": true) appear first. */
        for (int pass = 0; pass < 2; pass++) {
            for (size_t i = 0; i < arr->as.array.len && n < max_n; i++) {
                const fly_json_t *it = arr->as.array.items[i];
                if (!it || it->kind != FLY_JSON_OBJECT) continue;
                const fly_json_t *lv = fly_json_obj_get(it, "loaded");
                bool is_loaded = (lv != nullptr && lv->kind == FLY_JSON_BOOL && lv->as.boolean);
                if ((pass == 0) != is_loaded) continue;
                const fly_json_t *idv = fly_json_obj_get(it, "id");
                if (!idv || idv->kind != FLY_JSON_STRING || idv->as.string.len == 0) {
                    idv = fly_json_obj_get(it, "name");
                }
                if (idv && idv->kind == FLY_JSON_STRING && idv->as.string.len > 0) {
                    list[n++] = fly_heap_strndup(idv->as.string.ptr, idv->as.string.len);
                }
            }
        }
    }
    fly_arena_destroy(&pa);
    fly_buf_free(&mc.body);
    if (n == 0) {
        FLY_LOGW("models", "parsed 0 models from %s", url);
        free(list);
        return FLY_ERR_NOT_FOUND;
    }
    FLY_LOGI("models", "loaded %zu models (first=%s)", n, list[0] ? list[0] : "");
    *out_models = list;
    *out_count = n;
    return FLY_OK;
}

typedef struct probe_acc {
    fly_buf_t text;
    char      err[256];
} probe_acc_t;

static int probe_sink_cb(const fly_assistant_event_t *ev, void *sink_ctx) {
    probe_acc_t *pa = (probe_acc_t *)sink_ctx;
    if (!ev || !pa) return 0;
    if (ev->kind == FLY_AEV_TEXT_DELTA && ev->delta != nullptr && pa->text.len < 200u) {
        size_t dl = strlen(ev->delta);
        if (dl > 200u - pa->text.len) dl = 200u - pa->text.len;
        (void)fly_buf_append(&pa->text, ev->delta, dl);
    } else if (ev->kind == FLY_AEV_ERROR) {
        if (ev->delta && ev->delta[0]) {
            snprintf(pa->err, sizeof(pa->err), "%s", ev->delta);
        } else if (ev->final_msg && ev->final_msg->error_message && ev->final_msg->error_message[0]) {
            snprintf(pa->err, sizeof(pa->err), "%s", ev->final_msg->error_message);
        }
    } else if (ev->kind == FLY_AEV_DONE && ev->final_msg &&
               ev->final_msg->error_message && ev->final_msg->error_message[0] && !pa->err[0]) {
        snprintf(pa->err, sizeof(pa->err), "%s", ev->final_msg->error_message);
    }
    return 0;
}

fly_status_t fly_runtime_probe_model(
    const char *provider,
    const char *model_id,
    const char *base_url,
    const char *api_key,
    uint32_t   *out_latency_ms,
    char       *out_detail,
    size_t      detail_cap
) {
    if (out_latency_ms) *out_latency_ms = 0;
    if (out_detail && detail_cap > 0) out_detail[0] = '\0';
    if (!provider || !provider[0] || !model_id || !model_id[0]) {
        if (out_detail) snprintf(out_detail, detail_cap, "Select a provider and model ID first");
        return FLY_ERR_INVALID_ARG;
    }

    const char *api = nullptr;
    fly_stream_fn sfn = select_stream_fn(provider, &api);
    if (!sfn) {
        if (out_detail) snprintf(out_detail, detail_cap, "Unsupported provider: %s", provider);
        return FLY_ERR_INVALID_ARG;
    }

    fly_tls_ctx_t *tls = nullptr;
    bool need_tls = (base_url && strncmp(base_url, "https://", 8) == 0) ||
                    (!base_url || !base_url[0]);
    if (need_tls && fly_tls_ctx_create(&tls) == FLY_OK) {
        size_t certs = 0;
        (void)fly_tls_load_system_ca(tls, &certs);
    }

    fly_model_t model = {
        .id = model_id,
        .name = model_id,
        .api = api,
        .provider = provider,
        .base_url = base_url ? base_url : "",
        .reasoning = false,
        .context_window = 32768u,
        .max_tokens = 32u,
    };
    fly_message_t msg = {};
    fly_content_block_t ub = { .kind = FLY_CONTENT_TEXT, .as.text.text = (char *)"Reply with OK" };
    msg.role = FLY_ROLE_USER;
    msg.content = &ub;
    msg.content_len = 1;
    fly_transcript_t tr = { .messages = &msg, .messages_len = 1 };
    fly_stream_opts_t sopts = {
        .api_key = (api_key && api_key[0]) ? api_key : nullptr,
        .session_id = "probe",
        .thinking_level = FLY_THINKING_OFF,
        .max_retry_delay_ms = 500u,
    };
    fly_provider_runtime_t prt = {
        .tls_ctx = tls,
        .max_retries = 0u,
        .base_delay_ms = 500u,
        .max_delay_ms = 500u,
    };

    probe_acc_t acc = {};
    fly_buf_init(&acc.text);
    FLY_LOGI("test", "probe provider=%s model=%s url=%s auth=%s",
             provider, model_id, (base_url && base_url[0]) ? base_url : "(default)",
             (api_key && api_key[0]) ? "yes" : "no");
    uint64_t t0 = fly_monotonic_ms();
    fly_status_t st = sfn(&model, &tr, &sopts, nullptr, probe_sink_cb, &acc, &prt);
    uint32_t lat = (uint32_t)(fly_monotonic_ms() - t0);
    if (out_latency_ms) *out_latency_ms = lat;

    if (tls) fly_tls_ctx_destroy(tls);

    if (st == FLY_OK && !acc.err[0]) {
        const char *txt = (acc.text.data && acc.text.len > 0) ? acc.text.data : "(empty reply)";
        /* Flatten newlines for compact status display. */
        char clean[200];
        size_t ci = 0;
        for (size_t i = 0; txt[i] && ci + 1 < sizeof(clean); i++) {
            clean[ci++] = (txt[i] == '\n' || txt[i] == '\r') ? ' ' : txt[i];
        }
        clean[ci] = '\0';
        if (out_detail) snprintf(out_detail, detail_cap, "%s", clean);
        FLY_LOGI("test", "OK %ums reply=\"%.120s\"", lat, clean);
        fly_buf_free(&acc.text);
        return FLY_OK;
    }

    const char *emsg = acc.err[0] ? acc.err : fly_status_str(st);
    if (out_detail) snprintf(out_detail, detail_cap, "%s", emsg);
    FLY_LOGE("test", "FAIL %ums err=%.180s", lat, emsg);
    fly_buf_free(&acc.text);
    return (st == FLY_OK) ? FLY_ERR_IO : st;
}

fly_status_t fly_runtime_summarize_title(
    const fly_runtime_t *rt,
    const char          *provider,
    const char          *model_id,
    const char          *base_url,
    const char          *api_key,
    const char          *session_id,
    const char          *excerpt,
    fly_cancel_t        *cancel,
    char                *out_title,
    size_t               out_cap
) {
    if (rt == nullptr || provider == nullptr || model_id == nullptr ||
        excerpt == nullptr || excerpt[0] == '\0' || out_title == nullptr || out_cap < 4) {
        return FLY_ERR_INVALID_ARG;
    }
    out_title[0] = '\0';

    const char *api = nullptr;
    fly_stream_fn sfn = select_stream_fn(provider, &api);
    if (sfn == nullptr) return FLY_ERR_INVALID_ARG;

    fly_model_t model = {
        .id = model_id,
        .name = model_id,
        .api = api,
        .provider = provider,
        .base_url = base_url != nullptr ? base_url : "",
        .reasoning = false,
        .context_window = 200000u,
        .max_tokens = 64u,
    };

    const char *sys_prompt =
        "Summarize this conversation into a concise, descriptive title of 3 to 6 words. "
        "Return ONLY the title text, with no quotes, no markdown, no prefixes, and no trailing punctuation. "
        "Match the primary language of the conversation.";

    fly_message_t msgs[2] = {};
    fly_content_block_t sys_blk = {
        .kind = FLY_CONTENT_TEXT,
        .as.text.text = (char *)sys_prompt,
    };
    msgs[0].role = FLY_ROLE_SYSTEM;
    msgs[0].content = &sys_blk;
    msgs[0].content_len = 1;

    fly_content_block_t usr_blk = {
        .kind = FLY_CONTENT_TEXT,
        .as.text.text = (char *)excerpt,
    };
    msgs[1].role = FLY_ROLE_USER;
    msgs[1].content = &usr_blk;
    msgs[1].content_len = 1;

    fly_transcript_t tr = { .messages = msgs, .messages_len = 2 };
    fly_stream_opts_t sopts = {
        .api_key = api_key,
        .session_id = session_id,
        .thinking_level = FLY_THINKING_OFF,
        .max_retry_delay_ms = 2000u,
    };
    fly_provider_runtime_t prt = rt->prov_rt;
    prt.max_retries = 1u;

    fly_buf_t acc;
    fly_buf_init(&acc);
    fly_status_t st = sfn(&model, &tr, &sopts, cancel, title_sink_cb, &acc, &prt);
    if (st == FLY_OK && acc.len > 0 && acc.data != nullptr) {
        st = fly_title_sanitize(acc.data, out_title, out_cap);
    } else if (st == FLY_OK) {
        st = FLY_ERR_NOT_FOUND;
    }
    fly_buf_free(&acc);
    return st;
}
