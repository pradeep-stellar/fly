#include "fly/module.h"
#include "fly/trace.h"
#include "provider_common.h"

typedef struct {
    const fly_model_t           *model;
    fly_assistant_event_sink_fn  sink;
    void                        *sink_ctx;
    fly_message_t                partial;
    fly_http_response_t          http_resp;
    fly_sse_parser_t             sse;
    fly_buf_t                    err_body;
    bool                         started;
    bool                         got_done;
    bool                         fatal_error;
} ant_stream_ctx_t;

/* The runtime appends a request-only [meter] user message before every call. It changes every
 * request, so marking it as a cache breakpoint would waste the write and push the marks off the
 * stable conversation. */
static bool is_meter_user_message(const fly_json_t *blocks) {
    if (blocks == nullptr || blocks->kind != FLY_JSON_ARRAY || blocks->as.array.len != 1) return false;
    const fly_json_t *blk = blocks->as.array.items[0];
    if (blk == nullptr || blk->kind != FLY_JSON_OBJECT) return false;
    const fly_json_t *text = fly_json_obj_get(blk, "text");
    return text != nullptr && text->kind == FLY_JSON_STRING &&
           text->as.string.len >= 7 && memcmp(text->as.string.ptr, "[meter]", 7) == 0;
}

static fly_status_t build_anthropic_body(
    fly_arena_t             *arena,
    const fly_model_t       *model,
    const fly_transcript_t  *tr,
    const fly_stream_opts_t *opts,
    bool                     cache,
    fly_buf_t               *out_body
) {
    fly_json_t *root = fly_json_new_object(arena);
    if (root == nullptr) return FLY_ERR_NO_MEMORY;

    (void)fly_json_obj_set(arena, root, "model", fly_json_new_string(arena, model->id, strlen(model->id)));
    uint32_t max_tok = model->max_tokens > 0 ? model->max_tokens : 4096u;
    uint32_t budget = 0;
    if (opts != nullptr && model->reasoning && opts->thinking_level != FLY_THINKING_OFF &&
        strstr(model->id, "claude") != nullptr) {
        switch (opts->thinking_level) {
            case FLY_THINKING_MINIMAL: budget = 1024u; break;
            case FLY_THINKING_LOW:     budget = 2048u; break;
            case FLY_THINKING_MEDIUM:  budget = 4096u; break;
            case FLY_THINKING_HIGH:    budget = 8192u; break;
            case FLY_THINKING_XHIGH:
            case FLY_THINKING_MAX:     budget = 16384u; break;
            default: break;
        }
        if (budget > 0 && max_tok <= budget) max_tok = budget + 1024u;
    }
    (void)fly_json_obj_set(arena, root, "max_tokens", fly_json_new_number(arena, (double)max_tok));
    (void)fly_json_obj_set(arena, root, "stream", fly_json_new_bool(arena, true));
    if (budget > 0) {
        fly_json_t *th = fly_json_new_object(arena);
        (void)fly_json_obj_set(arena, th, "type", fly_json_new_string(arena, "enabled", 7));
        (void)fly_json_obj_set(arena, th, "budget_tokens", fly_json_new_number(arena, (double)budget));
        (void)fly_json_obj_set(arena, root, "thinking", th);
    }

    fly_buf_t sys_text;
    fly_buf_init(&sys_text);
    (void)fly_prov_collect_system_text(tr, &sys_text);
    if (sys_text.len > 0) {
        /* Structured system block with ephemeral prompt-cache breakpoint. */
        fly_json_t *sarr = fly_json_new_array(arena);
        fly_json_t *sb = fly_json_new_object(arena);
        fly_json_t *cc = fly_json_new_object(arena);
        (void)fly_json_obj_set(arena, sb, "type", fly_json_new_string(arena, "text", 4));
        (void)fly_json_obj_set(arena, sb, "text", fly_json_new_string(arena, sys_text.data, sys_text.len));
        (void)fly_json_obj_set(arena, cc, "type", fly_json_new_string(arena, "ephemeral", 9));
        if (cache) (void)fly_json_obj_set(arena, sb, "cache_control", cc);
        (void)fly_json_arr_push(arena, sarr, sb);
        (void)fly_json_obj_set(arena, root, "system", sarr);
    }
    fly_buf_free(&sys_text);

    fly_tool_decl_t *tools = nullptr;
    size_t tools_len = 0;
    (void)fly_prov_collect_tools(arena, tr, &tools, &tools_len);
    if (tools_len > 0) {
        fly_json_t *tarr = fly_json_new_array(arena);
        for (size_t i = 0; i < tools_len; ++i) {
            fly_json_t *to = fly_json_new_object(arena);
            (void)fly_json_obj_set(arena, to, "name", fly_json_new_string(arena, tools[i].name, strlen(tools[i].name)));
            (void)fly_json_obj_set(arena, to, "description", fly_json_new_string(arena, tools[i].description != nullptr ? tools[i].description : "", tools[i].description != nullptr ? strlen(tools[i].description) : 0));
            fly_json_t *schema = nullptr;
            char serr[64];
            if (tools[i].parameters_json != nullptr &&
                fly_json_parse(arena, tools[i].parameters_json, strlen(tools[i].parameters_json), &schema, serr, sizeof(serr)) == FLY_OK) {
                (void)fly_json_obj_set(arena, to, "input_schema", schema);
            } else {
                (void)fly_json_obj_set(arena, to, "input_schema", fly_json_new_object(arena));
            }
            if (cache && i + 1 == tools_len) {
                fly_json_t *tcc = fly_json_new_object(arena);
                (void)fly_json_obj_set(arena, tcc, "type", fly_json_new_string(arena, "ephemeral", 9));
                (void)fly_json_obj_set(arena, to, "cache_control", tcc);
            }
            (void)fly_json_arr_push(arena, tarr, to);
        }
        (void)fly_json_obj_set(arena, root, "tools", tarr);
    }

    fly_json_t *msgs = fly_json_new_array(arena);
    for (size_t i = 0; i < tr->messages_len; ++i) {
        const fly_message_t *m = &tr->messages[i];
        if (m->role == FLY_ROLE_SYSTEM) continue;

        fly_json_t *mo = fly_json_new_object(arena);
        fly_json_t *carr = fly_json_new_array(arena);

        if (m->role == FLY_ROLE_USER) {
            (void)fly_json_obj_set(arena, mo, "role", fly_json_new_string(arena, "user", 4));
            for (size_t c = 0; c < m->content_len; ++c) {
                if (m->content[c].kind == FLY_CONTENT_TEXT && m->content[c].as.text.text != nullptr) {
                    fly_json_t *b = fly_json_new_object(arena);
                    (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "text", 4));
                    (void)fly_json_obj_set(arena, b, "text", fly_json_new_string(arena, m->content[c].as.text.text, strlen(m->content[c].as.text.text)));
                    (void)fly_json_arr_push(arena, carr, b);
                } else if (m->content[c].kind == FLY_CONTENT_IMAGE &&
                           m->content[c].as.image.data_base64 != nullptr &&
                           m->content[c].as.image.mime_type != nullptr) {
                    fly_json_t *b = fly_json_new_object(arena);
                    fly_json_t *src = fly_json_new_object(arena);
                    (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "image", 5));
                    (void)fly_json_obj_set(arena, src, "type", fly_json_new_string(arena, "base64", 6));
                    (void)fly_json_obj_set(arena, src, "media_type", fly_json_new_string(arena, m->content[c].as.image.mime_type, strlen(m->content[c].as.image.mime_type)));
                    (void)fly_json_obj_set(arena, src, "data", fly_json_new_string(arena, m->content[c].as.image.data_base64, strlen(m->content[c].as.image.data_base64)));
                    (void)fly_json_obj_set(arena, b, "source", src);
                    (void)fly_json_arr_push(arena, carr, b);
                }
            }
        } else if (m->role == FLY_ROLE_ASSISTANT) {
            (void)fly_json_obj_set(arena, mo, "role", fly_json_new_string(arena, "assistant", 9));
            for (size_t c = 0; c < m->content_len; ++c) {
                if (m->content[c].kind == FLY_CONTENT_TEXT && m->content[c].as.text.text != nullptr) {
                    fly_json_t *b = fly_json_new_object(arena);
                    (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "text", 4));
                    (void)fly_json_obj_set(arena, b, "text", fly_json_new_string(arena, m->content[c].as.text.text, strlen(m->content[c].as.text.text)));
                    (void)fly_json_arr_push(arena, carr, b);
                } else if (m->content[c].kind == FLY_CONTENT_IMAGE &&
                           m->content[c].as.image.data_base64 != nullptr &&
                           m->content[c].as.image.mime_type != nullptr) {
                    fly_json_t *b = fly_json_new_object(arena);
                    fly_json_t *src = fly_json_new_object(arena);
                    (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "image", 5));
                    (void)fly_json_obj_set(arena, src, "type", fly_json_new_string(arena, "base64", 6));
                    (void)fly_json_obj_set(arena, src, "media_type", fly_json_new_string(arena, m->content[c].as.image.mime_type, strlen(m->content[c].as.image.mime_type)));
                    (void)fly_json_obj_set(arena, src, "data", fly_json_new_string(arena, m->content[c].as.image.data_base64, strlen(m->content[c].as.image.data_base64)));
                    (void)fly_json_obj_set(arena, b, "source", src);
                    (void)fly_json_arr_push(arena, carr, b);
                } else if (m->content[c].kind == FLY_CONTENT_TOOL_CALL) {
                    const fly_tool_call_t *tc = &m->content[c].as.tool_call;
                    fly_json_t *b = fly_json_new_object(arena);
                    (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "tool_use", 8));
                    (void)fly_json_obj_set(arena, b, "id", fly_json_new_string(arena, tc->id, strlen(tc->id)));
                    (void)fly_json_obj_set(arena, b, "name", fly_json_new_string(arena, tc->name, strlen(tc->name)));
                    fly_json_t *inp = nullptr;
                    char aerr[64];
                    if (tc->args_json != nullptr && fly_json_parse(arena, tc->args_json, strlen(tc->args_json), &inp, aerr, sizeof(aerr)) == FLY_OK) {
                        (void)fly_json_obj_set(arena, b, "input", inp);
                    } else {
                        (void)fly_json_obj_set(arena, b, "input", fly_json_new_object(arena));
                    }
                    (void)fly_json_arr_push(arena, carr, b);
                }
            }
        } else if (m->role == FLY_ROLE_TOOL_RESULT) {
            (void)fly_json_obj_set(arena, mo, "role", fly_json_new_string(arena, "user", 4));
            fly_json_t *b = fly_json_new_object(arena);
            (void)fly_json_obj_set(arena, b, "type", fly_json_new_string(arena, "tool_result", 11));
            (void)fly_json_obj_set(arena, b, "tool_use_id", fly_json_new_string(arena, m->tool_call_id, strlen(m->tool_call_id)));
            (void)fly_json_obj_set(arena, b, "is_error", fly_json_new_bool(arena, m->is_error));
            if (m->content_len > 0 && m->content[0].kind == FLY_CONTENT_TEXT && m->content[0].as.text.text != nullptr) {
                (void)fly_json_obj_set(arena, b, "content", fly_json_new_string(arena, m->content[0].as.text.text, strlen(m->content[0].as.text.text)));
            }
            (void)fly_json_arr_push(arena, carr, b);
        } else {
            continue;
        }

        (void)fly_json_obj_set(arena, mo, "content", carr);
        (void)fly_json_arr_push(arena, msgs, mo);
    }
    /* Cache the conversation too. The mark on the newest message saves it for the next request; the one before finds what the last request saved. */
    size_t marks = cache ? 2 : 0;
    for (size_t i = msgs->as.array.len; i-- > 0 && marks > 0;) {
        const fly_json_t *role = fly_json_obj_get(msgs->as.array.items[i], "role");
        const fly_json_t *blocks = fly_json_obj_get(msgs->as.array.items[i], "content");
        if (role == nullptr || role->kind != FLY_JSON_STRING || role->as.string.len == 0 || role->as.string.ptr[0] != 'u' ||
            blocks == nullptr || blocks->kind != FLY_JSON_ARRAY || blocks->as.array.len == 0) continue;
        if (is_meter_user_message(blocks)) continue;
        /* Results of tools that ran together form one step, so mark only the last of them. */
        if (marks == 1 && i + 1 < msgs->as.array.len) {
            const fly_json_t *next_role = fly_json_obj_get(msgs->as.array.items[i + 1], "role");
            if (next_role != nullptr && next_role->kind == FLY_JSON_STRING && next_role->as.string.len > 0 && next_role->as.string.ptr[0] == 'u') continue;
        }
        fly_json_t *last = blocks->as.array.items[blocks->as.array.len - 1];
        const fly_json_t *text = fly_json_obj_get(last, "text");
        if (text != nullptr && text->kind == FLY_JSON_STRING && text->as.string.len == 0) continue; /* the API refuses a mark on empty text */
        fly_json_t *cc = fly_json_new_object(arena);
        (void)fly_json_obj_set(arena, cc, "type", fly_json_new_string(arena, "ephemeral", 9));
        (void)fly_json_obj_set(arena, last, "cache_control", cc);
        marks--;
    }
    (void)fly_json_obj_set(arena, root, "messages", msgs);
    return fly_json_stringify(root, out_body);
}

static fly_stop_reason_t map_anthropic_stop(const char *s) {
    if (s == nullptr) return FLY_STOP_STOP;
    if (strcmp(s, "end_turn") == 0 || strcmp(s, "stop_sequence") == 0) return FLY_STOP_STOP;
    if (strcmp(s, "max_tokens") == 0) return FLY_STOP_LENGTH;
    if (strcmp(s, "tool_use") == 0) return FLY_STOP_TOOL_USE;
    return FLY_STOP_STOP;
}

static int anthropic_on_sse(const fly_sse_event_t *ev, void *ctx) {
    ant_stream_ctx_t *sc = (ant_stream_ctx_t *)ctx;
    fly_arena_t arena;
    fly_arena_init(&arena, 4096u);
    fly_json_t *root = nullptr;
    char err[64];
    if (fly_json_parse(&arena, ev->data.ptr, ev->data.len, &root, err, sizeof(err)) != FLY_OK ||
        root->kind != FLY_JSON_OBJECT) {
        fly_arena_destroy(&arena);
        return 0;
    }

    const fly_json_t *type_n = fly_json_obj_get(root, "type");
    const char *type = (type_n != nullptr && type_n->kind == FLY_JSON_STRING) ? type_n->as.string.ptr : "";

    if (strcmp(type, "message_start") == 0) {
        const fly_json_t *m = fly_json_obj_get(root, "message");
        const fly_json_t *u = m != nullptr ? fly_json_obj_get(m, "usage") : nullptr;
        if (u != nullptr) {
            const fly_json_t *in = fly_json_obj_get(u, "input_tokens");
            const fly_json_t *cr = fly_json_obj_get(u, "cache_read_input_tokens");
            const fly_json_t *cw = fly_json_obj_get(u, "cache_creation_input_tokens");
            if (in != nullptr && in->kind == FLY_JSON_NUMBER) sc->partial.usage.input = (uint64_t)in->as.number;
            if (cr != nullptr && cr->kind == FLY_JSON_NUMBER) sc->partial.usage.cache_read = (uint64_t)cr->as.number;
            if (cw != nullptr && cw->kind == FLY_JSON_NUMBER) sc->partial.usage.cache_write = (uint64_t)cw->as.number;
        }
        sc->started = true;
        fly_assistant_event_t aev = { .kind = FLY_AEV_START, .partial = &sc->partial };
        sc->sink(&aev, sc->sink_ctx);
    } else if (strcmp(type, "content_block_start") == 0) {
        const fly_json_t *idx_n = fly_json_obj_get(root, "index");
        const fly_json_t *cb = fly_json_obj_get(root, "content_block");
        size_t idx = (idx_n != nullptr && idx_n->kind == FLY_JSON_NUMBER) ? (size_t)idx_n->as.number : 0;
        const fly_json_t *ct = cb != nullptr ? fly_json_obj_get(cb, "type") : nullptr;
        const char *ctype = (ct != nullptr && ct->kind == FLY_JSON_STRING) ? ct->as.string.ptr : "";

        if (strcmp(ctype, "text") == 0) {
            fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_TEXT);
            if (blk != nullptr && blk->as.text.text == nullptr) blk->as.text.text = fly_heap_strdup("");
            fly_assistant_event_t aev = { .kind = FLY_AEV_TEXT_START, .content_index = idx, .partial = &sc->partial };
            sc->sink(&aev, sc->sink_ctx);
        } else if (strcmp(ctype, "thinking") == 0) {
            fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_THINKING);
            if (blk != nullptr && blk->as.thinking.thinking == nullptr) blk->as.thinking.thinking = fly_heap_strdup("");
            fly_assistant_event_t aev = { .kind = FLY_AEV_THINKING_START, .content_index = idx, .partial = &sc->partial };
            sc->sink(&aev, sc->sink_ctx);
        } else if (strcmp(ctype, "tool_use") == 0) {
            fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_TOOL_CALL);
            const fly_json_t *id_n = fly_json_obj_get(cb, "id");
            const fly_json_t *name_n = fly_json_obj_get(cb, "name");
            if (blk != nullptr) {
                free(blk->as.tool_call.id);
                free(blk->as.tool_call.name);
                blk->as.tool_call.id = fly_heap_strdup(id_n != nullptr && id_n->kind == FLY_JSON_STRING ? id_n->as.string.ptr : "");
                blk->as.tool_call.name = fly_heap_strdup(name_n != nullptr && name_n->kind == FLY_JSON_STRING ? name_n->as.string.ptr : "");
                if (blk->as.tool_call.args_json == nullptr) blk->as.tool_call.args_json = fly_heap_strdup("");
                fly_assistant_event_t aev = {
                    .kind = FLY_AEV_TOOLCALL_START,
                    .content_index = idx,
                    .tool_call_id = blk->as.tool_call.id,
                    .tool_name = blk->as.tool_call.name,
                    .partial = &sc->partial,
                };
                sc->sink(&aev, sc->sink_ctx);
            }
        }
    } else if (strcmp(type, "content_block_delta") == 0) {
        const fly_json_t *idx_n = fly_json_obj_get(root, "index");
        const fly_json_t *d = fly_json_obj_get(root, "delta");
        size_t idx = (idx_n != nullptr && idx_n->kind == FLY_JSON_NUMBER) ? (size_t)idx_n->as.number : 0;
        const fly_json_t *dt = d != nullptr ? fly_json_obj_get(d, "type") : nullptr;
        const char *dtype = (dt != nullptr && dt->kind == FLY_JSON_STRING) ? dt->as.string.ptr : "";

        if (strcmp(dtype, "text_delta") == 0) {
            const fly_json_t *t = fly_json_obj_get(d, "text");
            if (t != nullptr && t->kind == FLY_JSON_STRING) {
                fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_TEXT);
                if (blk != nullptr) fly_prov_append_str(&blk->as.text.text, t->as.string.ptr, t->as.string.len);
                fly_assistant_event_t aev = { .kind = FLY_AEV_TEXT_DELTA, .content_index = idx, .delta = t->as.string.ptr, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            }
        } else if (strcmp(dtype, "thinking_delta") == 0) {
            const fly_json_t *t = fly_json_obj_get(d, "thinking");
            if (t != nullptr && t->kind == FLY_JSON_STRING) {
                fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_THINKING);
                if (blk != nullptr) fly_prov_append_str(&blk->as.thinking.thinking, t->as.string.ptr, t->as.string.len);
                fly_assistant_event_t aev = { .kind = FLY_AEV_THINKING_DELTA, .content_index = idx, .delta = t->as.string.ptr, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            }
        } else if (strcmp(dtype, "input_json_delta") == 0) {
            const fly_json_t *pj = fly_json_obj_get(d, "partial_json");
            if (pj != nullptr && pj->kind == FLY_JSON_STRING) {
                fly_content_block_t *blk = fly_prov_ensure_block(&sc->partial, idx, FLY_CONTENT_TOOL_CALL);
                if (blk != nullptr) fly_prov_append_str(&blk->as.tool_call.args_json, pj->as.string.ptr, pj->as.string.len);
                fly_assistant_event_t aev = { .kind = FLY_AEV_TOOLCALL_DELTA, .content_index = idx, .delta = pj->as.string.ptr, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            }
        }
    } else if (strcmp(type, "content_block_stop") == 0) {
        const fly_json_t *idx_n = fly_json_obj_get(root, "index");
        size_t idx = (idx_n != nullptr && idx_n->kind == FLY_JSON_NUMBER) ? (size_t)idx_n->as.number : 0;
        if (idx < sc->partial.content_len) {
            fly_content_block_t *blk = &sc->partial.content[idx];
            if (blk->kind == FLY_CONTENT_TEXT) {
                fly_assistant_event_t aev = { .kind = FLY_AEV_TEXT_END, .content_index = idx, .content = blk->as.text.text, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            } else if (blk->kind == FLY_CONTENT_THINKING) {
                fly_assistant_event_t aev = { .kind = FLY_AEV_THINKING_END, .content_index = idx, .content = blk->as.thinking.thinking, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            } else if (blk->kind == FLY_CONTENT_TOOL_CALL) {
                if (blk->as.tool_call.args_json == nullptr || blk->as.tool_call.args_json[0] == '\0') {
                    free(blk->as.tool_call.args_json);
                    blk->as.tool_call.args_json = fly_heap_strdup("{}");
                }
                fly_assistant_event_t aev = { .kind = FLY_AEV_TOOLCALL_END, .content_index = idx, .tool_call = &blk->as.tool_call, .partial = &sc->partial };
                sc->sink(&aev, sc->sink_ctx);
            }
        }
    } else if (strcmp(type, "message_delta") == 0) {
        const fly_json_t *d = fly_json_obj_get(root, "delta");
        const fly_json_t *sr = d != nullptr ? fly_json_obj_get(d, "stop_reason") : nullptr;
        if (sr != nullptr && sr->kind == FLY_JSON_STRING) {
            sc->partial.stop_reason = map_anthropic_stop(sr->as.string.ptr);
        }
        const fly_json_t *u = fly_json_obj_get(root, "usage");
        if (u != nullptr) {
            const fly_json_t *out_n = fly_json_obj_get(u, "output_tokens");
            if (out_n != nullptr && out_n->kind == FLY_JSON_NUMBER) {
                sc->partial.usage.output = (uint64_t)out_n->as.number;
            }
            sc->partial.usage.total_tokens = sc->partial.usage.input + sc->partial.usage.output + sc->partial.usage.cache_read + sc->partial.usage.cache_write;
        }
    } else if (strcmp(type, "message_stop") == 0) {
        if (sc->partial.stop_reason == FLY_STOP_PENDING) sc->partial.stop_reason = FLY_STOP_STOP;
        sc->got_done = true;
        fly_assistant_event_t aev = { .kind = FLY_AEV_DONE, .final_msg = &sc->partial, .reason = sc->partial.stop_reason, .usage = sc->partial.usage };
        sc->sink(&aev, sc->sink_ctx);
    } else if (strcmp(type, "error") == 0) {
        const fly_json_t *eo = fly_json_obj_get(root, "error");
        const fly_json_t *em = eo != nullptr ? fly_json_obj_get(eo, "message") : nullptr;
        const char *msg = (em != nullptr && em->kind == FLY_JSON_STRING) ? em->as.string.ptr : "Anthropic stream error";
        free(sc->partial.error_message);
        sc->partial.error_message = fly_heap_strdup(msg);
        sc->partial.stop_reason = FLY_STOP_ERROR;
        sc->fatal_error = true;
        fly_assistant_event_t aev = { .kind = FLY_AEV_ERROR, .final_msg = &sc->partial, .reason = FLY_STOP_ERROR };
        sc->sink(&aev, sc->sink_ctx);
    }

    fly_arena_destroy(&arena);
    return 0;
}

static int ant_on_resp(const fly_http_response_t *resp, void *ctx) {
    ant_stream_ctx_t *sc = (ant_stream_ctx_t *)ctx;
    sc->http_resp = *resp;
    return 0;
}

static int ant_on_chunk(const char *data, size_t len, void *ctx) {
    ant_stream_ctx_t *sc = (ant_stream_ctx_t *)ctx;
    if (sc->http_resp.status >= 400) {
        (void)fly_buf_append(&sc->err_body, data, len);
        return 0;
    }
    return fly_sse_feed(&sc->sse, data, len) == FLY_OK ? 0 : -1;
}

fly_status_t fly_provider_anthropic_stream(
    const fly_model_t           *model,
    const fly_transcript_t      *transcript,
    const fly_stream_opts_t     *opts,
    fly_cancel_t                *cancel,
    fly_assistant_event_sink_fn  sink,
    void                        *sink_ctx,
    void                        *fn_ctx
) {
    fly_provider_runtime_t *rt = (fly_provider_runtime_t *)fn_ctx;
    uint32_t max_retries = (rt != nullptr && rt->max_retries > 0) ? rt->max_retries : 3u;
    uint32_t base_delay = (rt != nullptr && rt->base_delay_ms > 0) ? rt->base_delay_ms : 2000u;
    uint32_t max_delay = (rt != nullptr && rt->max_delay_ms > 0) ? rt->max_delay_ms : 60000u;

    fly_arena_t arena;
    fly_arena_init(&arena, 8192u);
    fly_buf_t body;
    fly_buf_init(&body);
    fly_status_t bst = build_anthropic_body(&arena, model, transcript, opts, rt == nullptr || !rt->no_prompt_cache, &body);
    fly_arena_destroy(&arena);
    if (bst != FLY_OK) {
        fly_buf_free(&body);
        fly_prov_emit_error_msg(model, FLY_STOP_ERROR, fly_status_str(bst), sink, sink_ctx);
        return bst;
    }

    char url[2304];
    fly_prov_build_url(model->base_url, "https://api.anthropic.com", "/v1/messages", url, sizeof(url));

    fly_http_header_t headers[4] = {
        { "Content-Type", "application/json" },
        { "Accept", "text/event-stream" },
        { "anthropic-version", "2023-06-01" },
        { "x-api-key", (opts != nullptr && opts->api_key != nullptr) ? opts->api_key : "" },
    };

    fly_http_request_t req = {
        .method = "POST",
        .url = url,
        .headers = headers,
        .headers_len = 4,
        .body = body.data,
        .body_len = body.len,
    };

    for (uint32_t attempt = 0; attempt <= max_retries; ++attempt) {
        ant_stream_ctx_t sc = { .model = model, .sink = sink, .sink_ctx = sink_ctx };
        (void)fly_message_init_assistant_empty(&sc.partial, model, FLY_STOP_PENDING, nullptr, fly_now_ms());
        fly_sse_init(&sc.sse, anthropic_on_sse, &sc);
        fly_buf_init(&sc.err_body);

        char err_buf[256] = {};
        uint64_t wire_t0 = fly_trace_now_us();
        fly_status_t st = fly_http_request_stream(
            fly_prov_get_tls(rt, url),
            &req,
            cancel,
            ant_on_resp,
            ant_on_chunk,
            &sc,
            err_buf,
            sizeof(err_buf)
        );
        {
            fly_trace_span_t ws = {
                .start_us = wire_t0,
                .end_us = fly_trace_now_us(),
                .bytes_out = body.len,
                .cat = FLY_TRACE_CAT_WIRE,
                .status = (st == FLY_OK && sc.http_resp.status >= 200 && sc.http_resp.status < 300) ? FLY_TRACE_OK : FLY_TRACE_WARN,
            };
            snprintf(ws.title, sizeof(ws.title), "anthropic");
            snprintf(ws.detail, sizeof(ws.detail), "POST %s · HTTP %d · %zu B · try %u · cache=%s",
                     url, sc.http_resp.status, body.len, attempt + 1u,
                     (rt == nullptr || !rt->no_prompt_cache) ? "on" : "off");
            fly_trace_span_add(&ws, body.data, body.len);
        }
        if (st == FLY_OK && sc.http_resp.status < 400) {
            (void)fly_sse_finish(&sc.sse);
        }

        if (fly_cancel_is_cancelled(cancel) || st == FLY_ERR_ABORTED) {
            fly_buf_free(&sc.err_body);
            fly_sse_destroy(&sc.sse);
            fly_message_free(&sc.partial);
            fly_buf_free(&body);
            fly_prov_emit_error_msg(model, FLY_STOP_ABORTED, "Operation aborted", sink, sink_ctx);
            return FLY_ERR_ABORTED;
        }

        if (st == FLY_OK && sc.http_resp.status >= 200 && sc.http_resp.status < 300) {
            if (!sc.got_done && !sc.fatal_error) {
                if (sc.partial.stop_reason == FLY_STOP_PENDING) sc.partial.stop_reason = FLY_STOP_STOP;
                fly_assistant_event_t aev = { .kind = FLY_AEV_DONE, .final_msg = &sc.partial, .reason = sc.partial.stop_reason, .usage = sc.partial.usage };
                sink(&aev, sink_ctx);
            }
            fly_buf_free(&sc.err_body);
            fly_sse_destroy(&sc.sse);
            fly_message_free(&sc.partial);
            fly_buf_free(&body);
            return FLY_OK;
        }

        bool retryable = (st != FLY_OK) || fly_http_is_retryable_status(sc.http_resp.status);
        if (retryable && attempt < max_retries) {
            uint32_t delay = fly_http_retry_delay_ms(attempt, base_delay, max_delay, sc.http_resp.retry_after_ms);
            fly_buf_free(&sc.err_body);
            fly_sse_destroy(&sc.sse);
            fly_message_free(&sc.partial);
            if (!fly_prov_sleep_cancelable(cancel, delay)) {
                fly_buf_free(&body);
                fly_prov_emit_error_msg(model, FLY_STOP_ABORTED, "Operation aborted", sink, sink_ctx);
                return FLY_ERR_ABORTED;
            }
            continue;
        }

        char msg[512];
        if (sc.http_resp.status >= 400) {
            snprintf(msg, sizeof(msg), "HTTP %d: %s", sc.http_resp.status, sc.err_body.data != nullptr ? sc.err_body.data : "request failed");
        } else {
            snprintf(msg, sizeof(msg), "%s", err_buf[0] != '\0' ? err_buf : fly_status_str(st));
        }
        fly_buf_free(&sc.err_body);
        fly_sse_destroy(&sc.sse);
        fly_message_free(&sc.partial);
        fly_buf_free(&body);
        fly_prov_emit_error_msg(model, FLY_STOP_ERROR, msg, sink, sink_ctx);
        return FLY_ERR_IO;
    }

    fly_buf_free(&body);
    return FLY_ERR_INTERNAL;
}

FLY_EXPORT_MODULE(prov_anthropic) = {
    .abi_version = FLY_ABI_VERSION,
    .name        = "anthropic-messages",
    .version     = FLY_VERSION,
    .kind_flags  = FLY_MOD_PROVIDER,
    .priority    = 20,
    .description = "Anthropic Messages API streaming provider",
    .init        = nullptr,
    .shutdown    = nullptr,
};
