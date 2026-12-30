#ifndef FLY_AGENT_H
#define FLY_AGENT_H

#include "fly/ai.h"
#include "fly/base.h"
#include "fly/json.h"

typedef enum : uint8_t {
    FLY_TOOL_EXEC_PARALLEL = 0,
    FLY_TOOL_EXEC_SEQUENTIAL,
} fly_tool_exec_mode_t;

typedef enum : uint8_t {
    FLY_QUEUE_ONE_AT_A_TIME = 0,
    FLY_QUEUE_ALL,
} fly_queue_mode_t;

typedef enum : uint8_t {
    FLY_TURN_DECISION_NONE = 0,
    FLY_TURN_DECISION_CONTINUE,
    FLY_TURN_DECISION_END,
} fly_turn_decision_t;

typedef struct fly_tool_result {
    fly_content_block_t *content;
    size_t               content_len;
    char                *details_json;    /* optional JSON string */
    bool                 is_error;
    bool                 terminate;       /* batch stops only if ALL results set true */
    fly_usage_t          usage;
} fly_tool_result_t;

void                       fly_tool_result_free(fly_tool_result_t *res);
[[nodiscard]] fly_status_t fly_tool_result_set_text(fly_tool_result_t *res, const char *text, bool is_error);

typedef void (*fly_tool_update_fn)(const fly_tool_result_t *partial, void *update_ctx);

typedef struct fly_tool_exec_ctx {
    const char         *tool_call_id;
    const char         *tool_name;
    const fly_json_t   *args;       /* validated & coerced, arena-scoped (read-only) */
    fly_arena_t        *arena;      /* scratch arena scoped to this tool invocation */
    fly_cancel_t       *cancel;     /* cooperative cancellation */
    fly_tool_update_fn  on_update;  /* thread-safe callback; may be nullptr */
    void               *update_ctx;
    void               *tool_ctx;
    bool                sandbox;    /* bash: nobody was asked, so limit what it can touch (macOS) */
} fly_tool_exec_ctx_t;

typedef struct fly_agent_tool {
    const char           *name;
    const char           *label;
    const char           *description;
    const char           *parameters_json; /* JSON Schema object string */
    fly_tool_exec_mode_t  execution_mode;
    bool                  has_execution_mode; /* false = inherit agent default */
    fly_status_t        (*execute)(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out_result);
    void                 *tool_ctx;
} fly_agent_tool_t;

/* ------------------------------------------------------------------------- */
/* Agent events (mirrors packages/agent/src/types.ts).                       */
/* ------------------------------------------------------------------------- */

typedef enum : uint8_t {
    FLY_AGENT_EV_START = 0,
    FLY_AGENT_EV_END,
    FLY_AGENT_EV_TURN_START,
    FLY_AGENT_EV_TURN_END,
    FLY_AGENT_EV_MESSAGE_START,
    FLY_AGENT_EV_MESSAGE_UPDATE,
    FLY_AGENT_EV_MESSAGE_END,
    FLY_AGENT_EV_TOOL_EXEC_START,
    FLY_AGENT_EV_TOOL_EXEC_UPDATE,
    FLY_AGENT_EV_TOOL_EXEC_END,
} fly_agent_event_kind_t;

typedef struct fly_agent_event {
    fly_agent_event_kind_t       kind;
    const fly_message_t         *message;
    const fly_message_t         *messages;
    size_t                       messages_len;
    const fly_message_t         *tool_results;
    size_t                       tool_results_len;
    const fly_assistant_event_t *assistant_event;
    const char                  *tool_call_id;
    const char                  *tool_name;
    const char                  *args_json;
    const fly_tool_result_t     *result;
    bool                         is_error;
    bool                         has_duration_ms;
    uint64_t                     duration_ms;
} fly_agent_event_t;

typedef void (*fly_agent_event_fn)(const fly_agent_event_t *event, void *ctx);

/* ------------------------------------------------------------------------- */
/* Hook contracts.                                                           */
/* ------------------------------------------------------------------------- */

typedef struct fly_before_tool_result {
    bool  block;
    char *reason;
    bool  terminate;
    bool  sandbox;
} fly_before_tool_result_t;

typedef struct fly_after_tool_override {
    bool                 replace_content;
    fly_content_block_t *content;
    size_t               content_len;
    bool                 replace_is_error;
    bool                 is_error;
    bool                 replace_terminate;
    bool                 terminate;
} fly_after_tool_override_t;

typedef struct fly_agent_hooks {
    void *ctx;
    fly_status_t (*before_tool_call)(
        const fly_tool_call_t    *tool_call,
        const fly_json_t         *args,
        fly_before_tool_result_t *out,
        void                     *ctx
    );
    fly_status_t (*after_tool_call)(
        const fly_tool_call_t   *tool_call,
        const fly_json_t        *args,
        const fly_tool_result_t *result,
        fly_after_tool_override_t *out,
        void                    *ctx
    );
    fly_turn_decision_t (*finish_turn)(
        const fly_message_t *assistant_msg,
        const fly_message_t *tool_results,
        size_t               tool_results_len,
        void                *ctx
    );
    const char *(*missing_tool_error)(const fly_tool_call_t *tool_call, void *ctx);
    const char *(*get_api_key)(const char *provider, void *ctx);
    void (*meter_line)(char *out, size_t cap, void *ctx); /* appended to the request only; not stored */
    /* Called before every model call. May rewrite agent->messages (e.g. compact).
     * force is set when the previous request failed as too long. Returns true if messages changed. */
    bool (*prepare_context)(void *ctx, bool force);
} fly_agent_hooks_t;

/* ------------------------------------------------------------------------- */
/* Message queue & Agent object.                                             */
/* ------------------------------------------------------------------------- */

typedef struct fly_message_queue {
    fly_message_t    *items;
    size_t            len;
    size_t            cap;
    fly_queue_mode_t  mode;
} fly_message_queue_t;

void                       fly_queue_init(fly_message_queue_t *q, fly_queue_mode_t mode);
void                       fly_queue_destroy(fly_message_queue_t *q);
[[nodiscard]] fly_status_t fly_queue_push_clone(fly_message_queue_t *q, const fly_message_t *msg);
[[nodiscard]] bool         fly_queue_has_items(const fly_message_queue_t *q);
[[nodiscard]] fly_status_t fly_queue_drain(fly_message_queue_t *q, fly_message_t **out_msgs, size_t *out_len);
void                       fly_queue_clear(fly_message_queue_t *q);

typedef struct fly_agent_config {
    fly_model_t          model;
    fly_thinking_level_t thinking_level;
    fly_tool_exec_mode_t tool_execution;
    fly_queue_mode_t     steering_mode;
    fly_queue_mode_t     follow_up_mode;
    const char          *session_id;
    const char          *system_prompt;
    fly_stream_fn        stream_fn;
    void                *stream_ctx;
    fly_agent_hooks_t    hooks;
} fly_agent_config_t;

typedef struct fly_agent {
    fly_agent_config_t    config;
    fly_message_t        *messages;
    size_t                messages_len;
    size_t                messages_cap;
    fly_agent_tool_t     *tools;
    size_t                tools_len;
    fly_message_queue_t   steering;
    fly_message_queue_t   follow_up;
    fly_cancel_t          cancel;
    fly_agent_event_fn    listener;
    void                 *listener_ctx;
    bool                  is_streaming;
    char                 *error_message;
} fly_agent_t;

[[nodiscard]] fly_status_t fly_agent_init(fly_agent_t *agent, const fly_agent_config_t *config);
void                       fly_agent_destroy(fly_agent_t *agent);
void                       fly_agent_subscribe(fly_agent_t *agent, fly_agent_event_fn fn, void *ctx);
[[nodiscard]] fly_status_t fly_agent_set_tools(fly_agent_t *agent, const fly_agent_tool_t *tools, size_t count);
[[nodiscard]] fly_status_t fly_agent_steer(fly_agent_t *agent, const fly_message_t *msg);
[[nodiscard]] fly_status_t fly_agent_follow_up(fly_agent_t *agent, const fly_message_t *msg);
void                       fly_agent_abort(fly_agent_t *agent);
[[nodiscard]] fly_status_t fly_agent_prompt_text(fly_agent_t *agent, const char *text);
[[nodiscard]] fly_status_t fly_agent_prompt_message(fly_agent_t *agent, const fly_message_t *msg);
[[nodiscard]] fly_status_t fly_agent_restore_messages(fly_agent_t *agent, const fly_message_t *msgs, size_t count);
/* Replace messages (prepending the system prompt) without clearing queues, cancel state or is_streaming. */
fly_status_t fly_agent_replace_messages(fly_agent_t *agent, const fly_message_t *msgs, size_t count);
void                       fly_agent_update_system_prompt(fly_agent_t *agent, const char *system_prompt);
void                       fly_agent_reset(fly_agent_t *agent);

#endif /* FLY_AGENT_H */
