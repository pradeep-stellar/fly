#include "fly/agent.h"

#include <stdlib.h>
#include <string.h>

/* Internal helper defined in tool_batch.c. */
fly_status_t fly_agent_execute_tool_batch(
    const fly_message_t     *assistant_msg,
    const fly_agent_tool_t  *tools,
    size_t                   tools_len,
    fly_tool_exec_mode_t     default_mode,
    fly_cancel_t            *cancel,
    const fly_agent_hooks_t *hooks,
    fly_agent_event_fn       listener,
    void                    *listener_ctx,
    fly_message_t          **out_results,
    size_t                  *out_len,
    bool                    *out_terminate
);

static void emit_ev(fly_agent_t *agent, const fly_agent_event_t *ev) {
    if (agent->listener != nullptr) {
        agent->listener(ev, agent->listener_ctx);
    }
}

static fly_status_t msg_vec_push_clone(
    fly_message_t       **items,
    size_t               *len,
    size_t               *cap,
    const fly_message_t  *msg
) {
    if (*len == *cap) {
        size_t new_cap = *cap == 0 ? 16u : (*cap) * 2;
        fly_message_t *grown = realloc(*items, new_cap * sizeof(fly_message_t));
        if (grown == nullptr) return FLY_ERR_NO_MEMORY;
        *items = grown;
        *cap = new_cap;
    }
    fly_status_t st = fly_message_clone(&(*items)[*len], msg);
    if (st != FLY_OK) return st;
    ++(*len);
    return FLY_OK;
}

static bool str_in_list(char **list, size_t len, const char *target) {
    for (size_t i = 0; i < len; ++i) {
        if (strcmp(list[i], target) == 0) return true;
    }
    return false;
}

static bool tool_in_array(const fly_agent_tool_t *tools, size_t len, const char *target) {
    for (size_t i = 0; i < len; ++i) {
        if (tools[i].name != nullptr && strcmp(tools[i].name, target) == 0) return true;
    }
    return false;
}

static fly_status_t build_tool_delta_message(
    const fly_agent_t *agent,
    bool              *out_has_delta,
    fly_message_t     *out_msg
) {
    *out_has_delta = false;
    memset(out_msg, 0, sizeof(*out_msg));

    char **declared = nullptr;
    size_t declared_len = 0;
    fly_status_t st = fly_transcript_current_tools(agent->messages, agent->messages_len, &declared, &declared_len);
    if (st != FLY_OK) return st;

    size_t added_count = 0;
    for (size_t i = 0; i < agent->tools_len; ++i) {
        if (agent->tools[i].name != nullptr && !str_in_list(declared, declared_len, agent->tools[i].name)) {
            ++added_count;
        }
    }
    size_t removed_count = 0;
    for (size_t i = 0; i < declared_len; ++i) {
        if (!tool_in_array(agent->tools, agent->tools_len, declared[i])) {
            ++removed_count;
        }
    }

    if (added_count == 0 && removed_count == 0) {
        fly_string_list_free(declared, declared_len);
        return FLY_OK;
    }

    out_msg->role = FLY_ROLE_SYSTEM;
    out_msg->timestamp_ms = fly_now_ms();
    if (added_count > 0) {
        out_msg->tools_added = calloc(added_count, sizeof(fly_tool_decl_t));
        if (out_msg->tools_added == nullptr) {
            fly_string_list_free(declared, declared_len);
            return FLY_ERR_NO_MEMORY;
        }
        size_t ai = 0;
        for (size_t i = 0; i < agent->tools_len; ++i) {
            if (agent->tools[i].name != nullptr && !str_in_list(declared, declared_len, agent->tools[i].name)) {
                out_msg->tools_added[ai].name = fly_heap_strdup(agent->tools[i].name);
                out_msg->tools_added[ai].description = fly_heap_strdup(agent->tools[i].description != nullptr ? agent->tools[i].description : "");
                out_msg->tools_added[ai].parameters_json = fly_heap_strdup(agent->tools[i].parameters_json != nullptr ? agent->tools[i].parameters_json : "{}");
                if (out_msg->tools_added[ai].name == nullptr ||
                    out_msg->tools_added[ai].description == nullptr ||
                    out_msg->tools_added[ai].parameters_json == nullptr) {
                    out_msg->tools_added_len = ai + 1;
                    fly_message_free(out_msg);
                    fly_string_list_free(declared, declared_len);
                    return FLY_ERR_NO_MEMORY;
                }
                ++ai;
            }
        }
        out_msg->tools_added_len = added_count;
    }
    if (removed_count > 0) {
        out_msg->tools_removed = calloc(removed_count, sizeof(char *));
        if (out_msg->tools_removed == nullptr) {
            fly_message_free(out_msg);
            fly_string_list_free(declared, declared_len);
            return FLY_ERR_NO_MEMORY;
        }
        size_t ri = 0;
        for (size_t i = 0; i < declared_len; ++i) {
            if (!tool_in_array(agent->tools, agent->tools_len, declared[i])) {
                out_msg->tools_removed[ri] = fly_heap_strdup(declared[i]);
                if (out_msg->tools_removed[ri] == nullptr) {
                    out_msg->tools_removed_len = ri + 1;
                    fly_message_free(out_msg);
                    fly_string_list_free(declared, declared_len);
                    return FLY_ERR_NO_MEMORY;
                }
                ++ri;
            }
        }
        out_msg->tools_removed_len = removed_count;
    }

    fly_string_list_free(declared, declared_len);
    *out_has_delta = true;
    return FLY_OK;
}

typedef struct {
    fly_agent_t   *agent;
    fly_message_t  current;
    bool           started;
    bool           finished;
} stream_sink_state_t;

static int stream_sink_cb(const fly_assistant_event_t *ev, void *sink_ctx) {
    stream_sink_state_t *st = (stream_sink_state_t *)sink_ctx;
    fly_agent_t *agent = st->agent;

    switch (ev->kind) {
        case FLY_AEV_START: {
            fly_message_free(&st->current);
            if (ev->partial != nullptr) {
                (void)fly_message_clone(&st->current, ev->partial);
            } else {
                (void)fly_message_init_assistant_empty(&st->current, &agent->config.model, FLY_STOP_PENDING, nullptr, fly_now_ms());
            }
            st->started = true;
            fly_agent_event_t aev = { .kind = FLY_AGENT_EV_MESSAGE_START, .message = &st->current };
            emit_ev(agent, &aev);
            break;
        }
        case FLY_AEV_TEXT_START:
        case FLY_AEV_TEXT_DELTA:
        case FLY_AEV_TEXT_END:
        case FLY_AEV_THINKING_START:
        case FLY_AEV_THINKING_DELTA:
        case FLY_AEV_THINKING_END:
        case FLY_AEV_TOOLCALL_START:
        case FLY_AEV_TOOLCALL_DELTA:
        case FLY_AEV_TOOLCALL_END: {
            if (ev->partial != nullptr) {
                fly_message_free(&st->current);
                (void)fly_message_clone(&st->current, ev->partial);
            }
            if (st->started) {
                fly_agent_event_t aev = {
                    .kind = FLY_AGENT_EV_MESSAGE_UPDATE,
                    .message = &st->current,
                    .assistant_event = ev,
                };
                emit_ev(agent, &aev);
            }
            break;
        }
        case FLY_AEV_DONE:
        case FLY_AEV_ERROR: {
            if (ev->final_msg != nullptr) {
                fly_message_free(&st->current);
                (void)fly_message_clone(&st->current, ev->final_msg);
            } else {
                st->current.stop_reason = ev->reason;
                st->current.usage = ev->usage;
            }
            st->finished = true;
            break;
        }
    }
    return 0;
}

static bool text_has_ci_ascii(const char *haystack, const char *needle) {
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0') return false;
    size_t nl = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nl && p[i] != '\0') {
            unsigned char a = (unsigned char)p[i], b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) break;
            i++;
        }
        if (i == nl) return true;
    }
    return false;
}

static bool error_is_context_overflow(const char *msg) {
    static const char *const k[] = {
        "prompt is too long", "context_length_exceeded", "context length", "maximum context",
        "too many tokens", "input is too long", "reduce the length of the messages",
        "request too large", "http 413", "exceeds the context", "exceeds maximum context",
        "token limit", "too long",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (text_has_ci_ascii(msg, k[i])) return true;
    }
    return false;
}

/* A compacted transcript has no tool declarations; redeclare the current tools before the request. */
static void ensure_tool_declarations(fly_agent_t *agent) {
    bool has_delta = false;
    fly_message_t delta_msg = {};
    if (build_tool_delta_message(agent, &has_delta, &delta_msg) == FLY_OK && has_delta) {
        (void)msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, &delta_msg);
        fly_message_free(&delta_msg);
    }
}

static fly_status_t stream_assistant_response(fly_agent_t *agent, fly_message_t *out_msg) {
    stream_sink_state_t sink_state = { .agent = agent };
    (void)fly_message_init_assistant_empty(&sink_state.current, &agent->config.model, FLY_STOP_PENDING, nullptr, fly_now_ms());

    const char *api_key = nullptr;
    if (agent->config.hooks.get_api_key != nullptr) {
        api_key = agent->config.hooks.get_api_key(agent->config.model.provider, agent->config.hooks.ctx);
    }
    fly_stream_opts_t opts = {
        .api_key = api_key,
        .session_id = agent->config.session_id,
        .thinking_level = agent->config.thinking_level,
        .max_retry_delay_ms = 60000u,
    };

    bool skip_prepare = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!skip_prepare && agent->config.hooks.prepare_context != nullptr &&
            agent->config.hooks.prepare_context(agent->config.hooks.ctx, false)) {
            ensure_tool_declarations(agent);
        }
        skip_prepare = false;

        fly_transcript_t tr = {
            .messages = agent->messages,
            .messages_len = agent->messages_len,
        };
        fly_message_t meter_msg = {};
        fly_message_t *tmp_msgs = nullptr;
        char meter[384];
        meter[0] = '\0';
        if (agent->config.hooks.meter_line != nullptr) {
            agent->config.hooks.meter_line(meter, sizeof(meter), agent->config.hooks.ctx);
        }
        if (meter[0] != '\0' && fly_message_init_user_text(&meter_msg, meter, fly_now_ms()) == FLY_OK) {
            tmp_msgs = malloc((agent->messages_len + 1u) * sizeof(*tmp_msgs));
            if (tmp_msgs != nullptr) {
                if (agent->messages_len > 0) {
                    memcpy(tmp_msgs, agent->messages, agent->messages_len * sizeof(*tmp_msgs));
                }
                tmp_msgs[agent->messages_len] = meter_msg;
                tr.messages = tmp_msgs;
                tr.messages_len = agent->messages_len + 1u;
            } else {
                fly_message_free(&meter_msg);
                memset(&meter_msg, 0, sizeof(meter_msg));
            }
        }

        fly_status_t st = FLY_ERR_UNSUPPORTED;
        if (agent->config.stream_fn != nullptr) {
            st = agent->config.stream_fn(&agent->config.model, &tr, &opts, &agent->cancel, stream_sink_cb, &sink_state, agent->config.stream_ctx);
        }
        free(tmp_msgs);
        fly_message_free(&meter_msg);

        if (!sink_state.finished) {
            if (fly_cancel_is_cancelled(&agent->cancel) || st == FLY_ERR_ABORTED) {
                sink_state.current.stop_reason = FLY_STOP_ABORTED;
                free(sink_state.current.error_message);
                sink_state.current.error_message = fly_heap_strdup("Operation aborted");
            } else if (st != FLY_OK) {
                sink_state.current.stop_reason = FLY_STOP_ERROR;
                free(sink_state.current.error_message);
                sink_state.current.error_message = fly_heap_strdup(fly_status_str(st));
            } else if (sink_state.current.stop_reason == FLY_STOP_PENDING) {
                sink_state.current.stop_reason = FLY_STOP_STOP;
            }
        }

        /* A request rejected as too long (nothing streamed yet) gets one forced compaction and retry. */
        if (attempt == 0 && !sink_state.started &&
            sink_state.current.stop_reason == FLY_STOP_ERROR &&
            error_is_context_overflow(sink_state.current.error_message) &&
            agent->config.hooks.prepare_context != nullptr &&
            agent->config.hooks.prepare_context(agent->config.hooks.ctx, true)) {
            ensure_tool_declarations(agent);
            fly_message_free(&sink_state.current);
            memset(&sink_state, 0, sizeof(sink_state));
            sink_state.agent = agent;
            (void)fly_message_init_assistant_empty(&sink_state.current, &agent->config.model, FLY_STOP_PENDING, nullptr, fly_now_ms());
            skip_prepare = true;
            continue;
        }
        break;
    }
    sink_state.current.thinking_level = agent->config.thinking_level;

    if (!sink_state.started) {
        fly_agent_event_t ms = { .kind = FLY_AGENT_EV_MESSAGE_START, .message = &sink_state.current };
        emit_ev(agent, &ms);
    }
    fly_agent_event_t me = { .kind = FLY_AGENT_EV_MESSAGE_END, .message = &sink_state.current };
    emit_ev(agent, &me);

    *out_msg = sink_state.current;
    return FLY_OK;
}

static size_t count_tool_calls(const fly_message_t *msg) {
    size_t n = 0;
    for (size_t i = 0; i < msg->content_len; ++i) {
        if (msg->content[i].kind == FLY_CONTENT_TOOL_CALL) ++n;
    }
    return n;
}

static void free_tool_decl_fields(fly_agent_tool_t *t) {
    free((void *)t->name);
    free((void *)t->label);
    free((void *)t->description);
    free((void *)t->parameters_json);
}

fly_status_t fly_agent_init(fly_agent_t *agent, const fly_agent_config_t *config) {
    if (agent == nullptr || config == nullptr) {
        return FLY_ERR_INVALID_ARG;
    }
    memset(agent, 0, sizeof(*agent));
    agent->config = *config;
    fly_queue_init(&agent->steering, config->steering_mode);
    fly_queue_init(&agent->follow_up, config->follow_up_mode);
    return fly_cancel_init(&agent->cancel);
}

void fly_agent_destroy(fly_agent_t *agent) {
    if (agent == nullptr) return;
    fly_message_array_free(agent->messages, agent->messages_len);
    agent->messages = nullptr;
    agent->messages_len = 0;
    agent->messages_cap = 0;
    for (size_t i = 0; i < agent->tools_len; ++i) {
        free_tool_decl_fields(&agent->tools[i]);
    }
    free(agent->tools);
    agent->tools = nullptr;
    agent->tools_len = 0;
    fly_queue_destroy(&agent->steering);
    fly_queue_destroy(&agent->follow_up);
    fly_cancel_destroy(&agent->cancel);
    free(agent->error_message);
    agent->error_message = nullptr;
}

void fly_agent_subscribe(fly_agent_t *agent, fly_agent_event_fn fn, void *ctx) {
    if (agent == nullptr) return;
    agent->listener = fn;
    agent->listener_ctx = ctx;
}

fly_status_t fly_agent_set_tools(fly_agent_t *agent, const fly_agent_tool_t *tools, size_t count) {
    if (agent == nullptr) return FLY_ERR_INVALID_ARG;
    fly_agent_tool_t *copy = count > 0 ? calloc(count, sizeof(fly_agent_tool_t)) : nullptr;
    if (count > 0 && copy == nullptr) return FLY_ERR_NO_MEMORY;

    for (size_t i = 0; i < count; ++i) {
        copy[i] = tools[i];
        copy[i].name = tools[i].name != nullptr ? fly_heap_strdup(tools[i].name) : nullptr;
        copy[i].label = tools[i].label != nullptr ? fly_heap_strdup(tools[i].label) : nullptr;
        copy[i].description = tools[i].description != nullptr ? fly_heap_strdup(tools[i].description) : nullptr;
        copy[i].parameters_json = tools[i].parameters_json != nullptr ? fly_heap_strdup(tools[i].parameters_json) : nullptr;
        if ((tools[i].name != nullptr && copy[i].name == nullptr) ||
            (tools[i].label != nullptr && copy[i].label == nullptr) ||
            (tools[i].description != nullptr && copy[i].description == nullptr) ||
            (tools[i].parameters_json != nullptr && copy[i].parameters_json == nullptr)) {
            for (size_t j = 0; j <= i; ++j) free_tool_decl_fields(&copy[j]);
            free(copy);
            return FLY_ERR_NO_MEMORY;
        }
    }

    for (size_t i = 0; i < agent->tools_len; ++i) {
        free_tool_decl_fields(&agent->tools[i]);
    }
    free(agent->tools);
    agent->tools = copy;
    agent->tools_len = count;
    return FLY_OK;
}

fly_status_t fly_agent_steer(fly_agent_t *agent, const fly_message_t *msg) {
    return fly_queue_push_clone(&agent->steering, msg);
}

fly_status_t fly_agent_follow_up(fly_agent_t *agent, const fly_message_t *msg) {
    return fly_queue_push_clone(&agent->follow_up, msg);
}

void fly_agent_abort(fly_agent_t *agent) {
    if (agent != nullptr) {
        fly_cancel_trigger(&agent->cancel);
    }
}

void fly_agent_reset(fly_agent_t *agent) {
    if (agent == nullptr) return;
    fly_message_array_free(agent->messages, agent->messages_len);
    agent->messages = nullptr;
    agent->messages_len = 0;
    agent->messages_cap = 0;
    fly_queue_clear(&agent->steering);
    fly_queue_clear(&agent->follow_up);
    fly_cancel_reset(&agent->cancel);
    free(agent->error_message);
    agent->error_message = nullptr;
    agent->is_streaming = false;
}

static fly_status_t append_and_emit(
    fly_agent_t         *agent,
    fly_message_t      **new_msgs,
    size_t              *new_len,
    size_t              *new_cap,
    const fly_message_t *msg
) {
    fly_status_t st = msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, msg);
    if (st != FLY_OK) return st;
    st = msg_vec_push_clone(new_msgs, new_len, new_cap, msg);
    if (st != FLY_OK) return st;
    fly_agent_event_t ms = { .kind = FLY_AGENT_EV_MESSAGE_START, .message = &agent->messages[agent->messages_len - 1] };
    fly_agent_event_t me = { .kind = FLY_AGENT_EV_MESSAGE_END,   .message = &agent->messages[agent->messages_len - 1] };
    emit_ev(agent, &ms);
    emit_ev(agent, &me);
    return FLY_OK;
}

fly_status_t fly_agent_prompt_message(fly_agent_t *agent, const fly_message_t *msg) {
    if (agent == nullptr || msg == nullptr) return FLY_ERR_INVALID_ARG;
    if (agent->is_streaming) return FLY_ERR_ALREADY_EXISTS;

    agent->is_streaming = true;
    fly_cancel_reset(&agent->cancel);
    free(agent->error_message);
    agent->error_message = nullptr;

    fly_message_t *new_msgs = nullptr;
    size_t new_len = 0;
    size_t new_cap = 0;

    fly_agent_event_t astart = { .kind = FLY_AGENT_EV_START };
    fly_agent_event_t tstart = { .kind = FLY_AGENT_EV_TURN_START };
    emit_ev(agent, &astart);
    emit_ev(agent, &tstart);

    /* Seed system prompt once at the start of a fresh transcript. */
    if (agent->messages_len == 0 && agent->config.system_prompt != nullptr && agent->config.system_prompt[0] != '\0') {
        fly_message_t sys_msg = {};
        fly_content_block_t sblk = {
            .kind = FLY_CONTENT_TEXT,
            .as.text.text = (char *)agent->config.system_prompt,
        };
        sys_msg.role = FLY_ROLE_SYSTEM;
        sys_msg.timestamp_ms = fly_now_ms();
        sys_msg.content = &sblk;
        sys_msg.content_len = 1;
        (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, &sys_msg);
    }

    /* Declare tool loadout changes before the initial prompt. */
    bool has_delta = false;
    fly_message_t delta_msg = {};
    if (build_tool_delta_message(agent, &has_delta, &delta_msg) == FLY_OK && has_delta) {
        (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, &delta_msg);
        fly_message_free(&delta_msg);
    }
    (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, msg);

    bool first_turn = true;
    bool explicit_continuation = false;
    fly_message_t *pending = nullptr;
    size_t pending_len = 0;
    (void)fly_queue_drain(&agent->steering, &pending, &pending_len);

    for (;;) {
        bool has_more_tool_calls = true;

        while (has_more_tool_calls || pending_len > 0) {
            if (!first_turn) {
                emit_ev(agent, &tstart);
            }
            first_turn = false;

            if (pending_len > 0) {
                bool pd = false;
                fly_message_t pdelta = {};
                if (build_tool_delta_message(agent, &pd, &pdelta) == FLY_OK && pd) {
                    (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, &pdelta);
                    fly_message_free(&pdelta);
                }
                for (size_t i = 0; i < pending_len; ++i) {
                    (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, &pending[i]);
                }
                fly_message_array_free(pending, pending_len);
                pending = nullptr;
                pending_len = 0;
            } else {
                /* Still announce tool loadout changes if modified mid-run. */
                bool pd = false;
                fly_message_t pdelta = {};
                if (build_tool_delta_message(agent, &pd, &pdelta) == FLY_OK && pd) {
                    (void)append_and_emit(agent, &new_msgs, &new_len, &new_cap, &pdelta);
                    fly_message_free(&pdelta);
                }
            }

            fly_message_t assistant_msg = {};
            (void)stream_assistant_response(agent, &assistant_msg);
            (void)msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, &assistant_msg);
            (void)msg_vec_push_clone(&new_msgs, &new_len, &new_cap, &assistant_msg);

            if (assistant_msg.stop_reason == FLY_STOP_ERROR || assistant_msg.stop_reason == FLY_STOP_ABORTED) {
                if (assistant_msg.error_message != nullptr) {
                    free(agent->error_message);
                    agent->error_message = fly_heap_strdup(assistant_msg.error_message);
                }
                if (agent->config.hooks.finish_turn != nullptr) {
                    (void)agent->config.hooks.finish_turn(&assistant_msg, nullptr, 0, agent->config.hooks.ctx);
                }
                fly_agent_event_t tend = { .kind = FLY_AGENT_EV_TURN_END, .message = &assistant_msg, .tool_results = nullptr, .tool_results_len = 0 };
                fly_agent_event_t aend = { .kind = FLY_AGENT_EV_END, .messages = new_msgs, .messages_len = new_len };
                emit_ev(agent, &tend);
                emit_ev(agent, &aend);
                fly_message_free(&assistant_msg);
                fly_message_array_free(pending, pending_len);
                fly_message_array_free(new_msgs, new_len);
                agent->is_streaming = false;
                return FLY_OK;
            }

            fly_message_t *tool_results = nullptr;
            size_t tool_results_len = 0;
            bool terminate_batch = false;
            has_more_tool_calls = false;

            if (count_tool_calls(&assistant_msg) > 0) {
                (void)fly_agent_execute_tool_batch(
                    &assistant_msg,
                    agent->tools,
                    agent->tools_len,
                    agent->config.tool_execution,
                    &agent->cancel,
                    &agent->config.hooks,
                    agent->listener,
                    agent->listener_ctx,
                    &tool_results,
                    &tool_results_len,
                    &terminate_batch
                );
                has_more_tool_calls = !terminate_batch;
                for (size_t i = 0; i < tool_results_len; ++i) {
                    (void)msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, &tool_results[i]);
                    (void)msg_vec_push_clone(&new_msgs, &new_len, &new_cap, &tool_results[i]);
                }
            }

            fly_turn_decision_t decision = FLY_TURN_DECISION_NONE;
            if (agent->config.hooks.finish_turn != nullptr) {
                decision = agent->config.hooks.finish_turn(&assistant_msg, tool_results, tool_results_len, agent->config.hooks.ctx);
            }

            fly_agent_event_t tend = {
                .kind = FLY_AGENT_EV_TURN_END,
                .message = &assistant_msg,
                .tool_results = tool_results,
                .tool_results_len = tool_results_len,
            };
            emit_ev(agent, &tend);

            fly_message_array_free(tool_results, tool_results_len);
            fly_message_free(&assistant_msg);

            if (decision == FLY_TURN_DECISION_END) {
                fly_agent_event_t aend = { .kind = FLY_AGENT_EV_END, .messages = new_msgs, .messages_len = new_len };
                emit_ev(agent, &aend);
                fly_message_array_free(new_msgs, new_len);
                agent->is_streaming = false;
                return FLY_OK;
            }

            explicit_continuation = (decision == FLY_TURN_DECISION_CONTINUE);
            (void)fly_queue_drain(&agent->steering, &pending, &pending_len);
            if (has_more_tool_calls || pending_len > 0) {
                explicit_continuation = false;
            }
        }

        (void)fly_queue_drain(&agent->follow_up, &pending, &pending_len);
        if (pending_len > 0) {
            explicit_continuation = false;
            continue;
        }
        if (explicit_continuation) {
            explicit_continuation = false;
            continue;
        }
        break;
    }

    fly_agent_event_t aend = { .kind = FLY_AGENT_EV_END, .messages = new_msgs, .messages_len = new_len };
    emit_ev(agent, &aend);
    fly_message_array_free(new_msgs, new_len);
    agent->is_streaming = false;
    return FLY_OK;
}

fly_status_t fly_agent_restore_messages(fly_agent_t *agent, const fly_message_t *msgs, size_t count) {
    if (agent == nullptr) return FLY_ERR_INVALID_ARG;
    fly_agent_reset(agent);
    if (agent->config.system_prompt != nullptr && agent->config.system_prompt[0] != '\0') {
        fly_message_t sys_msg = {};
        fly_content_block_t sblk = {
            .kind = FLY_CONTENT_TEXT,
            .as.text.text = (char *)agent->config.system_prompt,
        };
        sys_msg.role = FLY_ROLE_SYSTEM;
        sys_msg.timestamp_ms = fly_now_ms();
        sys_msg.content = &sblk;
        sys_msg.content_len = 1;
        fly_status_t st = msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, &sys_msg);
        if (st != FLY_OK) return st;
    }
    for (size_t i = 0; i < count; i++) {
        fly_status_t st = msg_vec_push_clone(&agent->messages, &agent->messages_len, &agent->messages_cap, &msgs[i]);
        if (st != FLY_OK) return st;
    }
    return FLY_OK;
}

fly_status_t fly_agent_replace_messages(fly_agent_t *agent, const fly_message_t *msgs, size_t count) {
    if (agent == nullptr) return FLY_ERR_INVALID_ARG;
    fly_message_t *next = nullptr;
    size_t next_len = 0;
    size_t next_cap = 0;
    if (agent->config.system_prompt != nullptr && agent->config.system_prompt[0] != '\0') {
        fly_message_t sys_msg = {};
        fly_content_block_t sblk = {
            .kind = FLY_CONTENT_TEXT,
            .as.text.text = (char *)agent->config.system_prompt,
        };
        sys_msg.role = FLY_ROLE_SYSTEM;
        sys_msg.timestamp_ms = fly_now_ms();
        sys_msg.content = &sblk;
        sys_msg.content_len = 1;
        fly_status_t st = msg_vec_push_clone(&next, &next_len, &next_cap, &sys_msg);
        if (st != FLY_OK) return st;
    }
    for (size_t i = 0; i < count; i++) {
        fly_status_t st = msg_vec_push_clone(&next, &next_len, &next_cap, &msgs[i]);
        if (st != FLY_OK) {
            fly_message_array_free(next, next_len);
            return st;
        }
    }
    fly_message_array_free(agent->messages, agent->messages_len);
    agent->messages = next;
    agent->messages_len = next_len;
    agent->messages_cap = next_cap;
    return FLY_OK;
}

void fly_agent_update_system_prompt(fly_agent_t *agent, const char *system_prompt) {
    if (agent == nullptr) return;
    agent->config.system_prompt = system_prompt;
    if (agent->messages_len > 0 && agent->messages[0].role == FLY_ROLE_SYSTEM &&
        agent->messages[0].content_len > 0 && agent->messages[0].content[0].kind == FLY_CONTENT_TEXT) {
        free(agent->messages[0].content[0].as.text.text);
        agent->messages[0].content[0].as.text.text = fly_heap_strdup(system_prompt != nullptr ? system_prompt : "");
    }
}

fly_status_t fly_agent_prompt_text(fly_agent_t *agent, const char *text) {
    fly_message_t msg = {};
    fly_status_t st = fly_message_init_user_text(&msg, text, fly_now_ms());
    if (st != FLY_OK) return st;
    st = fly_agent_prompt_message(agent, &msg);
    fly_message_free(&msg);
    return st;
}
