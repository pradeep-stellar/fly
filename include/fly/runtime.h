#ifndef FLY_RUNTIME_H
#define FLY_RUNTIME_H

#include "fly/agent.h"
#include "fly/api.h"
#include "fly/guardrails.h"
#include "fly/lsp.h"
#include "fly/providers.h"
#include "fly/mcp.h"
#include "fly/stdio_tools.h"
#include "fly/store.h"
#include "fly/tls.h"
#include "fly/toml.h"
#include "fly/tools.h"

#include <pthread.h>
#include <stdio.h>

typedef enum : uint8_t {
    FLY_MODE_PRINT = 0,
    FLY_MODE_JSON,
    FLY_MODE_RPC,
    FLY_MODE_GUI,
} fly_mode_t;

typedef struct fly_runtime_opts {
    fly_mode_t  mode;
    const char *db_path;       /* nullptr = ~/.fly/fly.db (unless no_session) */
    const char *cwd;           /* nullptr = current working directory */
    bool        no_session;
    bool        continue_last;
    const char *session_id;    /* --session or --session-id */
    const char *fork_from_id;
    const char *session_name;
    const char *provider;      /* default "anthropic" */
    const char *model_id;      /* default provider model */
    const char *base_url;      /* optional override (e.g. local proxy/mock) */
    const char *api_key;       /* optional CLI override */
    const char *thinking;      /* off|minimal|low|medium|high|xhigh|max */
    const char *tools_csv;     /* nullptr = default 4 tools */
    bool        no_tools;
    int         subagent_depth;
    const char *prompt_text;
    fly_host_ext_state_t *ext_state; /* borrowed from fly_registry_t */
    fly_api_t            *api;       /* borrowed from fly_registry_t */
} fly_runtime_opts_t;

typedef struct fly_provider_profile {
    char name[64];      /* user-defined alias, e.g. "claude", "openrouter", "ollama" */
    char api[32];       /* "anthropic" | "openai-completions" | "openai-responses" */
    char base_url[512];
    char model[256];
    char aux_model[256]; /* optional fast model for auto-titling & /compact */
    bool has_key;
} fly_provider_profile_t;

/* What the user is asked in "ask" mode, and which lasting answers can be offered. */
typedef struct fly_approval_req {
    const char *tool, *args_json, *cwd;
    const char *prefix;    /* "make test": commands starting with this; empty = not on offer */
    bool        can_exact; /* this exact command */
    bool        can_tool;  /* this tool, whatever its input */
    bool        unconfined; /* it already ran and the sandbox blocked part of it: run it again without? */
} fly_approval_req_t;

typedef enum {
    FLY_APPROVE_NO = 0,
    FLY_APPROVE_ONCE,
    FLY_APPROVE_EXACT, /* the rest also save a rule */
    FLY_APPROVE_PREFIX,
    FLY_APPROVE_TOOL,
    FLY_APPROVE_SESSION = 8, /* added to one of those: only for this session */
} fly_approval_t;

typedef struct fly_remote_server {
    char name[64];         /* [remotes.<name>] identifier */
    char host[192];        /* SSH target, e.g. user@host or ~/.ssh/config alias */
    char port[16];         /* optional TCP port digits (empty = ssh default) */
    char fly_bin[192];     /* remote fly executable path (default: "fly") */
    char default_cwd[512]; /* optional remote folder */
} fly_remote_server_t;

typedef struct fly_runtime {
    fly_runtime_opts_t      opts;
    char                    cwd[1024];
    char                    db_path[1024];
    char                    provider_buf[128];
    char                    model_buf[256];
    char                    base_url_buf[1024];
    char                   *api_key;
    /* Named multi-provider profiles ([providers.<name>] in config.toml, keys in SQLite auth). */
    fly_provider_profile_t *profiles;
    size_t                  profile_count;
    char                    active_profile[64];
    /* Optional fast/cheap auxiliary model for session titling & compaction. */
    char                    aux_provider_buf[128];
    char                    aux_model_buf[256];
    char                    aux_base_url_buf[1024];
    char                   *aux_api_key;
    fly_toml_doc_t          config;
    fly_store_t            *store;
    pthread_mutex_t         tls_mu;
    bool                    tls_mu_init;
    fly_tls_ctx_t          *tls_ctx;
    fly_provider_runtime_t  prov_rt;
    fly_workspace_record_t  workspace;
    fly_session_record_t    session;
    fly_mutation_queue_t   *mutation_queue;
    fly_tool_env_t          tool_env;
    fly_stdio_server_t    **stdio_servers;
    size_t                  stdio_servers_len;
    fly_mcp_server_t      **mcp_servers;
    size_t                  mcp_servers_len;
    char                  **mcp_commands;
    size_t                  mcp_commands_len;
    fly_remote_server_t    *remotes;
    size_t                  remote_count;
    fly_lsp_server_t      **lsp_servers;
    size_t                  lsp_servers_len;
    int                     subagent_depth;
    fly_host_ext_state_t   *ext_state;
    fly_agent_t             agent;
    fly_agent_event_fn      event_hook;
    void                   *event_hook_ctx;
    char                    last_entry_id[64];
    char                   *last_assistant_text;
    char                   *system_prompt_buf;
    size_t                  project_doc_count;
    fly_usage_t             session_usage;
    fly_usage_t             turn_usage;          /* reset on AGENT_EV_START; shown in the meter */
    uint32_t                turn_calls;          /* assistant replies in this prompt; meter shows call N+1 */
    uint64_t                last_context_tokens; /* provider-reported context of the last reply */
    bool                    compacting;
    uint32_t                compact_count;
    bool                    turn_modified_files;
    double                  trace_turn_cost;
    char                    trace_turn_status[16];
    uint8_t                 tool_mode; /* 0=auto, 1=ask, 2=readonly */
    uint64_t                prompt_started_ms; /* AGENT_EV_START; meter elapsed time */
    int                   (*approve_tool_fn)(const fly_approval_req_t *req, void *ctx); /* fly_approval_t, plus FLY_APPROVE_SESSION */
    void                  (*tool_allowed_fn)(const char *tool_call_id, const char *why, void *ctx); /* why one ran unasked, or how */
    void                   *approve_tool_ctx; /* for both */
    char                    allow_session_id[64]; /* subagents: use the rules of the session that started them */
} fly_runtime_t;

[[nodiscard]] fly_status_t fly_runtime_init(fly_runtime_t *rt, const fly_runtime_opts_t *opts);
void                       fly_runtime_destroy(fly_runtime_t *rt);
void                       fly_runtime_set_event_hook(fly_runtime_t *rt, fly_agent_event_fn fn, void *ctx);
void fly_runtime_profiles_load(fly_runtime_t *rt);
[[nodiscard]] fly_status_t fly_runtime_profile_upsert(
    fly_runtime_t *rt,
    const char    *name,
    const char    *api,
    const char    *base_url,
    const char    *model,
    const char    *api_key /* nullptr/empty preserves existing stored key */
);
[[nodiscard]] fly_status_t fly_runtime_profile_delete(fly_runtime_t *rt, const char *name);
[[nodiscard]] fly_status_t fly_runtime_profile_use(fly_runtime_t *rt, const char *name);
[[nodiscard]] fly_status_t fly_runtime_profile_set_aux(fly_runtime_t *rt, const char *name, const char *aux_model);
void fly_runtime_profiles_write_toml(const fly_runtime_t *rt, FILE *fp);

/* Runtime MCP server command list management ([mcp] commands = ["alias=cmd", ...]). */
void                       fly_runtime_mcp_commands_load(fly_runtime_t *rt);
[[nodiscard]] fly_status_t fly_runtime_mcp_command_add(fly_runtime_t *rt, const char *entry);
[[nodiscard]] fly_status_t fly_runtime_mcp_command_remove(fly_runtime_t *rt, size_t idx);
void                       fly_runtime_mcp_write_toml(const fly_runtime_t *rt, FILE *fp);
[[nodiscard]] fly_status_t fly_runtime_mcp_reload(fly_runtime_t *rt, size_t *out_connected);

/* Saved SSH remote fly servers ([remotes.<name>] in config.toml). */
void                       fly_runtime_remotes_load(fly_runtime_t *rt);
[[nodiscard]] fly_status_t fly_runtime_remote_add(fly_runtime_t *rt, const fly_remote_server_t *srv);
[[nodiscard]] fly_status_t fly_runtime_remote_remove(fly_runtime_t *rt, size_t idx);
void                       fly_runtime_remotes_write_toml(const fly_runtime_t *rt, FILE *fp);

[[nodiscard]] fly_status_t fly_runtime_set_model(fly_runtime_t *rt, const char *provider, const char *model_id);
[[nodiscard]] fly_status_t fly_runtime_set_thinking(fly_runtime_t *rt, const char *level_str);
[[nodiscard]] fly_status_t fly_runtime_set_tool_mode(fly_runtime_t *rt, const char *mode_str);
[[nodiscard]] fly_status_t fly_runtime_new_session(fly_runtime_t *rt, const char *custom_id, const char *parent_id);
[[nodiscard]] fly_status_t fly_runtime_switch_session(fly_runtime_t *rt, const char *session_id);
const char                *fly_runtime_trust_key(const fly_runtime_t *rt);
const char                *fly_runtime_memory_scope(const fly_runtime_t *rt, char *out, size_t cap);
void                       fly_runtime_apply_workspace_defaults(fly_runtime_t *rt, const fly_workspace_record_t *ws);
[[nodiscard]] fly_status_t fly_runtime_set_cwd(fly_runtime_t *rt, const char *new_cwd);
void                       fly_runtime_rebuild_system_prompt(fly_runtime_t *rt);
void                       fly_runtime_refresh_tools(fly_runtime_t *rt);
[[nodiscard]] fly_status_t fly_runtime_replay_session(fly_runtime_t *rt);
[[nodiscard]] uint64_t     fly_runtime_estimate_context_tokens(const fly_runtime_t *rt);
[[nodiscard]] uint64_t     fly_runtime_context_tokens(const fly_runtime_t *rt);
void                       fly_runtime_format_meter(const fly_runtime_t *rt, char *out, size_t cap);

typedef struct fly_context_stats {
    uint64_t system_tokens;
    uint64_t project_doc_tokens;
    uint64_t plan_memory_tokens;
    uint64_t user_tokens;
    uint64_t assistant_tokens;
    uint64_t tool_tokens;
    uint64_t image_tokens;
    uint64_t total_tokens;
    uint32_t context_window;
} fly_context_stats_t;

void fly_runtime_context_stats(const fly_runtime_t *rt, fly_context_stats_t *out);
void fly_runtime_resolve_aux(
    const fly_runtime_t *rt,
    const char         **out_provider,
    const char         **out_model,
    const char         **out_base_url,
    const char         **out_api_key
);
[[nodiscard]] fly_status_t fly_runtime_compact(
    fly_runtime_t *rt,
    const char    *custom_instructions,
    uint64_t       keep_recent_tokens,
    char         **out_summary
);
typedef struct fly_image_attachment {
    char *mime_type;
    char *data_base64;
} fly_image_attachment_t;

[[nodiscard]] fly_status_t fly_runtime_run_prompt(fly_runtime_t *rt, const char *text);
[[nodiscard]] fly_status_t fly_runtime_run_prompt_with_images(
    fly_runtime_t                *rt,
    const char                   *text,
    const fly_image_attachment_t *images,
    size_t                        image_count
);
[[nodiscard]] fly_status_t fly_runtime_fork_session(
    fly_runtime_t *rt,
    const char    *up_to_text, /* optional matching user/assistant body; nullptr = fork full */
    size_t         max_entries
);
/* Non-destructive branch fork strictly BEFORE the matching user message text. */
[[nodiscard]] fly_status_t fly_runtime_fork_before_text(
    fly_runtime_t *rt,
    const char    *user_text
);

/* Fetch live model IDs from provider's /v1/models endpoint (caller frees each string & array). */
[[nodiscard]] fly_status_t fly_runtime_fetch_models(
    fly_runtime_t *rt,
    char        ***out_models,
    size_t        *out_count
);

/* Fast single-shot connectivity probe (0 retries) verifying the selected model actually responds. */
[[nodiscard]] fly_status_t fly_runtime_probe_model(
    const char *provider,
    const char *model_id,
    const char *base_url,
    const char *api_key,
    uint32_t   *out_latency_ms,
    char       *out_detail,
    size_t      detail_cap
);

/* Multi-harness skill discovery across .fly, .claude, .codex, .opencode, .agents. */
typedef struct fly_skill_entry {
    char harness[24];
    char scope[16];
    char name[128];
    char path[1408];
} fly_skill_entry_t;

size_t fly_runtime_discover_skills(
    const fly_runtime_t *rt,
    fly_skill_entry_t   *out,
    size_t               max_out
);

/* Granular permission check helper (config.toml: tool_allow / tool_deny CSV glob patterns). */
bool fly_runtime_tool_pattern_match(const char *csv_patterns, const char *tool_name, const char *args_json);

/* Session title summarization (pure C23, thread-safe snapshot call). */
[[nodiscard]] fly_status_t fly_title_sanitize(const char *raw, char *out, size_t out_cap);
[[nodiscard]] fly_status_t fly_runtime_summarize_title(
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
);

/* Shared JSONL wire serialization (matches ../pi/docs/json.md). */
void fly_json_write_session_header(FILE *fp, const fly_session_record_t *sess);
void fly_json_write_message(fly_buf_t *out, const fly_message_t *msg);
void fly_json_write_agent_event(FILE *fp, const fly_agent_event_t *ev);
void fly_json_write_agent_settled(FILE *fp, bool aborted);

/* Mode entry points. */
int fly_mode_print_run(fly_runtime_t *rt, const char *prompt_text);
int fly_mode_json_run(fly_runtime_t *rt, const char *prompt_text);
int fly_mode_rpc_run(fly_runtime_t *rt);
#ifdef FLY_HAVE_GUI
#define FLY_GUI_EXIT_RELOAD 42

int fly_mode_gui_run(fly_runtime_t *rt);
int fly_gui_self_test(void);
int fly_gui_bench(void);
int fly_gui_write_icon_ppm(const char *path);
#endif

#endif /* FLY_RUNTIME_H */
