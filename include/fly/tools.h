#ifndef FLY_TOOLS_H
#define FLY_TOOLS_H

#include "fly/agent.h"
#include "fly/base.h"
#include "fly/toml.h"

/* Exact defaults matching ../pi/packages/coding-agent/src/core/tools/truncate.ts. */
constexpr size_t FLY_DEFAULT_MAX_LINES = 2000u;
constexpr size_t FLY_DEFAULT_MAX_BYTES = 50u * 1024u;
constexpr size_t FLY_GREP_MAX_LINE_LEN = 500u;

typedef struct fly_trunc_result {
    char  *content;               /* heap-allocated */
    bool   truncated;
    bool   truncated_by_bytes;
    bool   truncated_by_lines;
    bool   first_line_exceeds_limit;
    bool   last_line_partial;
    size_t total_lines;
    size_t total_bytes;
    size_t output_lines;
    size_t output_bytes;
} fly_trunc_result_t;

void                       fly_trunc_result_free(fly_trunc_result_t *r);
[[nodiscard]] fly_status_t fly_truncate_head(const char *content, size_t len, size_t max_lines, size_t max_bytes, fly_trunc_result_t *out);
[[nodiscard]] fly_status_t fly_truncate_tail(const char *content, size_t len, size_t max_lines, size_t max_bytes, fly_trunc_result_t *out);

/* Shortens output of a command it knows. False = leave it alone. `name` gets the filter used. */
bool fly_compact_output(const fly_toml_doc_t *cfg, const char *cmd, const char *raw, size_t len, fly_buf_t *out, char name[48]);

/* Per-path file mutation serialization queue (prevents parallel edit/write races). */
typedef struct fly_mutation_queue fly_mutation_queue_t;
[[nodiscard]] fly_mutation_queue_t *fly_mutation_queue_create(void);
void                                fly_mutation_queue_destroy(fly_mutation_queue_t *q);
void                                fly_mutation_queue_lock(fly_mutation_queue_t *q, const char *path);
void                                fly_mutation_queue_unlock(fly_mutation_queue_t *q, const char *path);

typedef struct fly_tls_ctx fly_tls_ctx_t;
typedef struct fly_store fly_store_t;

typedef struct fly_tool_env {
    const char           *cwd;
    fly_mutation_queue_t *mutation_queue;
    fly_tls_ctx_t      *(*ensure_tls)(void *ctx);
    void                 *tls_ctx_owner;
    const fly_toml_doc_t *config;
    fly_store_t          *store;
    _Atomic bool          full_output; /* /short-output off; the GUI may flip it during a command */
    bool                (*ask_unconfined)(void *owner, const char *call_id, const fly_json_t *args); /* may the blocked command run again without the sandbox? owner = tls_ctx_owner */
} fly_tool_env_t;

/* Built-in v1 default coding tools (read, bash, edit, write, web_search, web_fetch). */
fly_agent_tool_t fly_tool_read_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_bash_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_script_make(fly_tool_env_t *env);
#ifdef __APPLE__
const char *fly_tool_sandbox_profile(void);
void        fly_tool_sandbox_dirs(const char *cwd, char *root, char *git, char *home);
#endif
fly_agent_tool_t fly_tool_edit_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_write_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_web_search_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_web_fetch_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_docs_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_glob_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_grep_make(fly_tool_env_t *env);
fly_agent_tool_t fly_tool_ls_make(fly_tool_env_t *env);

#endif /* FLY_TOOLS_H */
