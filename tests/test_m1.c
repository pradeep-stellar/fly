#define _POSIX_C_SOURCE 200809L

#include "fly/agent.h"
#include "fly/ai.h"
#include "fly/base.h"
#include "fly/json.h"
#include "fly/schema.h"
#include "fly/trace.h"

#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++g_failures;                                                                   \
            return;                                                                         \
        }                                                                                   \
    } while (0)

static void sleep_ms(unsigned ms) {
    struct timespec ts = {
        .tv_sec = (time_t)(ms / 1000u),
        .tv_nsec = (long)((ms % 1000u) * 1000000u),
    };
    nanosleep(&ts, nullptr);
}

/* ------------------------------------------------------------------------- */
/* fly_base unit tests                                                       */
/* ------------------------------------------------------------------------- */

static void test_arena_and_str(void) {
    fly_arena_t arena;
    fly_arena_init(&arena, 64);

    char *a = fly_arena_strdup(&arena, "hello");
    CHECK(strcmp(a, "hello") == 0);
    /* Force chaining across blocks. */
    char *big = fly_arena_alloc(&arena, 256);
    CHECK(big != nullptr);
    memset(big, 'x', 255);
    big[255] = '\0';
    CHECK(strlen(big) == 255);

    fly_arena_reset(&arena);
    char *b = fly_arena_strdup(&arena, "after-reset");
    CHECK(strcmp(b, "after-reset") == 0);
    fly_arena_destroy(&arena);

    fly_buf_t buf;
    fly_buf_init(&buf);
    CHECK(fly_buf_append_fmt(&buf, "n=%d %s", 42, "ok") == FLY_OK);
    CHECK(strcmp(buf.data, "n=42 ok") == 0);
    fly_buf_free(&buf);

    /* Multi-byte UTF-8 boundary check: "é" is 0xC3 0xA9 */
    const char *u = "a\xC3\xA9z";
    CHECK(fly_utf8_prev_boundary(u, 2) == 1);
    CHECK(fly_utf8_next_boundary(u, 4, 2) == 3);
}

static void test_map(void) {
    fly_map_t map;
    fly_map_init(&map);

    int vals[40];
    char key[32];
    for (int i = 0; i < 40; ++i) {
        vals[i] = i * 10;
        snprintf(key, sizeof(key), "key-%d", i);
        CHECK(fly_map_set(&map, key, &vals[i]) == FLY_OK);
    }
    CHECK(fly_map_count(&map) == 40);
    CHECK(*(int *)fly_map_get(&map, "key-17") == 170);

    void *deleted = nullptr;
    CHECK(fly_map_del(&map, "key-17", &deleted));
    CHECK(*(int *)deleted == 170);
    CHECK(!fly_map_has(&map, "key-17"));
    CHECK(fly_map_count(&map) == 39);

    CHECK(fly_map_set(&map, "key-17", &vals[0]) == FLY_OK);
    CHECK(*(int *)fly_map_get(&map, "key-17") == 0);
    CHECK(fly_map_count(&map) == 40);
    fly_map_destroy(&map);
}

static void *cancel_thread_fn(void *arg) {
    fly_cancel_t *c = (fly_cancel_t *)arg;
    sleep_ms(25);
    fly_cancel_trigger(c);
    return nullptr;
}

static void test_cancel_and_ids(void) {
    fly_cancel_t cancel;
    CHECK(fly_cancel_init(&cancel) == FLY_OK);
    CHECK(!fly_cancel_is_cancelled(&cancel));

    pthread_t th;
    CHECK(pthread_create(&th, nullptr, cancel_thread_fn, &cancel) == 0);

    struct pollfd pfd = { .fd = fly_cancel_fd(&cancel), .events = POLLIN };
    int rc = poll(&pfd, 1, 2000);
    pthread_join(th, nullptr);
    CHECK(rc == 1);
    CHECK(fly_cancel_is_cancelled(&cancel));

    fly_cancel_reset(&cancel);
    CHECK(!fly_cancel_is_cancelled(&cancel));
    fly_cancel_destroy(&cancel);

    char hex[9];
    fly_random_hex_id(hex);
    CHECK(strlen(hex) == 8);

    char uuid[37];
    fly_uuidv7(uuid);
    CHECK(strlen(uuid) == 36);
    CHECK(uuid[14] == '7'); /* version 7 */

    char iso[32];
    fly_format_iso8601(0, iso);
    CHECK(strcmp(iso, "1970-01-01T00:00:00.000Z") == 0);
}

static void test_json_and_u2028(void) {
    fly_arena_t arena;
    fly_arena_init(&arena, 4096);

    const char *src = "{\"msg\":\"hi\\n\\uD83D\\uDE00\xe2\x80\xa8" "end\",\"nums\":[1,-2.5,true,false,null]}";
    fly_json_t *val = nullptr;
    char err[128];
    CHECK(fly_json_parse(&arena, src, strlen(src), &val, err, sizeof(err)) == FLY_OK);
    CHECK(val->kind == FLY_JSON_OBJECT);

    fly_json_t *msg = fly_json_obj_get(val, "msg");
    CHECK(msg != nullptr && msg->kind == FLY_JSON_STRING);
    CHECK(strstr(msg->as.string.ptr, "\xF0\x9F\x98\x80") != nullptr);
    CHECK(strstr(msg->as.string.ptr, "\xe2\x80\xa8") != nullptr);

    fly_buf_t out;
    fly_buf_init(&out);
    CHECK(fly_json_stringify(val, &out) == FLY_OK);
    fly_json_t *reparsed = nullptr;
    CHECK(fly_json_parse(&arena, out.data, out.len, &reparsed, err, sizeof(err)) == FLY_OK);
    CHECK(fly_json_equal(val, reparsed));
    fly_buf_free(&out);

    /* Reject trailing garbage. */
    CHECK(fly_json_parse(&arena, "123 456", 7, &val, err, sizeof(err)) == FLY_ERR_PARSE);
    fly_arena_destroy(&arena);
}

static void test_schema_validation_and_coercion(void) {
    fly_arena_t arena;
    fly_arena_init(&arena, 8192);

    const char *schema_src =
        "{"
        "  \"type\":\"object\","
        "  \"required\":[\"path\"],"
        "  \"additionalProperties\":false,"
        "  \"properties\":{"
        "    \"path\":{\"type\":\"string\",\"minLength\":1},"
        "    \"limit\":{\"type\":\"integer\",\"minimum\":1},"
        "    \"flag\":{\"type\":\"boolean\"},"
        "    \"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
        "    \"opt\":{\"type\":\"string\"}"
        "  }"
        "}";
    fly_json_t *schema = nullptr;
    char err[128];
    CHECK(fly_json_parse(&arena, schema_src, strlen(schema_src), &schema, err, sizeof(err)) == FLY_OK);

    /* Loose coercion: "42" -> 42, "true" -> true, "alpha" -> ["alpha"], opt:null dropped. */
    const char *args_src = "{\"path\":\"a.c\",\"limit\":\"42\",\"flag\":\"true\",\"tags\":\"alpha\",\"opt\":null}";
    fly_json_t *args = nullptr;
    CHECK(fly_json_parse(&arena, args_src, strlen(args_src), &args, err, sizeof(err)) == FLY_OK);

    fly_buf_t verr;
    fly_buf_init(&verr);
    CHECK(fly_schema_validate_and_coerce(&arena, schema, &args, &verr) == FLY_OK);
    CHECK(fly_json_obj_get(args, "limit")->kind == FLY_JSON_NUMBER);
    CHECK(fly_json_obj_get(args, "limit")->as.number == 42.0);
    CHECK(fly_json_obj_get(args, "flag")->kind == FLY_JSON_BOOL);
    CHECK(fly_json_obj_get(args, "flag")->as.boolean == true);
    CHECK(fly_json_obj_get(args, "tags")->kind == FLY_JSON_ARRAY);
    CHECK(fly_json_obj_get(args, "tags")->as.array.len == 1);
    CHECK(fly_json_obj_get(args, "opt") == nullptr);

    /* Missing required property & bad extra property. */
    const char *bad_src = "{\"extra\":123}";
    fly_json_t *bad = nullptr;
    CHECK(fly_json_parse(&arena, bad_src, strlen(bad_src), &bad, err, sizeof(err)) == FLY_OK);
    fly_buf_reset(&verr);
    CHECK(fly_schema_validate_and_coerce(&arena, schema, &bad, &verr) == FLY_ERR_VALIDATION);
    CHECK(strstr(verr.data, "path: missing") != nullptr);
    CHECK(strstr(verr.data, "additional property") != nullptr);

    fly_buf_free(&verr);
    fly_arena_destroy(&arena);
}

static void test_trace_sha256_vectors(void) {
    struct { const char *input; const char *want; } cases[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char hex[65] = { 0 };
        fly_trace_sha256_hex((const uint8_t *)cases[i].input, strlen(cases[i].input), hex);
        CHECK(strcmp(hex, cases[i].want) == 0);
    }
    /* Lengths at every final-block boundary must not loop or hash wrong. */
    struct { size_t len; const char *want; char ch; } bounds[] = {
        { 56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a", 'a' },
        { 60, "42f2d97335669f86846b721a8aa58551a46564eaf6977e3b4836d4645e3e3ed2", 'x' },
        { 63, "a96b8773f21910f6b1fc287629c1533b494d82301420aa3cfe7d8ebbc18ace77", 'y' },
        { 64, "72996563049cc84daa2c3f31fd5c3d10770e69d6ebbb8da5b6d76db303dbae43", 'z' },
        { 120, "864bacb2b3f3b4c49e904e197a03783d6825bc7738ce9e945b14c75dca2b3ff7", 'm' },
    };
    for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
        char buf[128];
        memset(buf, bounds[i].ch, bounds[i].len);
        char hex[65] = { 0 };
        fly_trace_sha256_hex((const uint8_t *)buf, bounds[i].len, hex);
        CHECK(strcmp(hex, bounds[i].want) == 0);
    }
}

/* ------------------------------------------------------------------------- */
/* Faux provider + agent loop integration tests                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    fly_stop_reason_t reason;
    const char       *thinking_delta;
    const char       *text_delta;
    const char       *tool_ids[4];
    const char       *tool_names[4];
    const char       *tool_args[4];
    size_t            tool_count;
    bool              wait_cancel;
    bool              fail_before_start;
    const char       *error_msg;
    fly_usage_t       usage;
} faux_turn_t;

typedef struct {
    const faux_turn_t *turns;
    size_t             turn_count;
    size_t             calls;
    size_t             saw_tool_added_events;
    size_t             saw_tool_removed_events;
    bool               saw_steering_text;
    char               last_user_text[128];
    char               seen[4][1024];
    size_t             seen_meter[4];
    size_t             seen_tool_decls[4];
} faux_provider_t;

static void test_meter_line_hook(char *out, size_t cap, void *ctx) {
    (void)ctx;
    snprintf(out, cap, "[meter] call 1 · context 10/128000 (0%%) · test");
}

static void append_seen(char *dst, size_t cap, size_t *off, const char *s) {
    if (s == nullptr || *off >= cap) return;
    int n = snprintf(dst + *off, cap - *off, "%s", s);
    if (n > 0) *off += (size_t)n;
    if (*off >= cap) *off = cap - 1;
}

static fly_status_t faux_stream(
    const fly_model_t           *model,
    const fly_transcript_t      *transcript,
    const fly_stream_opts_t     *opts,
    fly_cancel_t                *cancel,
    fly_assistant_event_sink_fn  sink,
    void                        *sink_ctx,
    void                        *fn_ctx
) {
    (void)opts;
    faux_provider_t *fp = (faux_provider_t *)fn_ctx;
    size_t idx = fp->calls++;

    /* Observe transcript metadata for assertions. */
    fp->saw_tool_added_events = 0;
    fp->saw_tool_removed_events = 0;
    fp->last_user_text[0] = '\0';
    if (idx < 4) {
        fp->seen[idx][0] = '\0';
        fp->seen_meter[idx] = 0;
        fp->seen_tool_decls[idx] = 0;
    }
    size_t seen_off = 0;
    for (size_t i = 0; i < transcript->messages_len; ++i) {
        const fly_message_t *m = &transcript->messages[i];
        const char *role_tag = m->role == FLY_ROLE_SYSTEM ? "[sys]" : m->role == FLY_ROLE_USER ? "[user]" :
                               m->role == FLY_ROLE_ASSISTANT ? "[asst]" : "[tool]";
        if (idx < 4) append_seen(fp->seen[idx], sizeof(fp->seen[idx]), &seen_off, role_tag);
        if (m->role == FLY_ROLE_SYSTEM) {
            fp->saw_tool_added_events += m->tools_added_len;
            fp->saw_tool_removed_events += m->tools_removed_len;
            if (idx < 4) fp->seen_tool_decls[idx] += m->tools_added_len;
        }
        if (m->role == FLY_ROLE_USER && m->content_len > 0 && m->content[0].kind == FLY_CONTENT_TEXT) {
            const char *txt = m->content[0].as.text.text != nullptr ? m->content[0].as.text.text : "";
            if (strncmp(txt, "[meter]", 7) == 0) {
                if (idx < 4) fp->seen_meter[idx]++;
            } else {
                snprintf(fp->last_user_text, sizeof(fp->last_user_text), "%s", txt);
                if (strstr(txt, "STEER") != nullptr) fp->saw_steering_text = true;
            }
        }
        for (size_t c = 0; c < m->content_len; ++c) {
            const fly_content_block_t *b = &m->content[c];
            if (idx >= 4) break;
            if (b->kind == FLY_CONTENT_TEXT && b->as.text.text != nullptr) {
                append_seen(fp->seen[idx], sizeof(fp->seen[idx]), &seen_off, b->as.text.text);
            } else if (b->kind == FLY_CONTENT_TOOL_CALL) {
                append_seen(fp->seen[idx], sizeof(fp->seen[idx]), &seen_off, b->as.tool_call.name);
                append_seen(fp->seen[idx], sizeof(fp->seen[idx]), &seen_off, b->as.tool_call.args_json);
            }
        }
        if (idx < 4) append_seen(fp->seen[idx], sizeof(fp->seen[idx]), &seen_off, "\n");
    }

    faux_turn_t turn = idx < fp->turn_count ? fp->turns[idx] : (faux_turn_t){ .reason = FLY_STOP_STOP, .text_delta = "done" };

    if (turn.fail_before_start) {
        fly_message_t em = {};
        (void)fly_message_init_assistant_empty(&em, model, FLY_STOP_ERROR, turn.error_msg, fly_now_ms());
        fly_assistant_event_t err = {
            .kind = FLY_AEV_ERROR,
            .final_msg = &em,
            .reason = FLY_STOP_ERROR,
        };
        sink(&err, sink_ctx);
        fly_message_free(&em);
        return FLY_OK;
    }

    if (turn.wait_cancel) {
        for (int i = 0; i < 100; ++i) {
            if (fly_cancel_is_cancelled(cancel)) {
                return FLY_ERR_ABORTED;
            }
            sleep_ms(10);
        }
    }

    fly_message_t msg = {};
    (void)fly_message_init_assistant_empty(&msg, model, FLY_STOP_PENDING, nullptr, fly_now_ms());
    fly_assistant_event_t start = { .kind = FLY_AEV_START, .partial = &msg };
    sink(&start, sink_ctx);

    size_t total_blocks = (turn.thinking_delta ? 1 : 0) + (turn.text_delta ? 1 : 0) + turn.tool_count;
    msg.content = total_blocks > 0 ? calloc(total_blocks, sizeof(fly_content_block_t)) : nullptr;
    size_t bi = 0;

    if (turn.thinking_delta != nullptr) {
        msg.content[bi].kind = FLY_CONTENT_THINKING;
        msg.content[bi].as.thinking.thinking = fly_heap_strdup(turn.thinking_delta);
        msg.content_len = bi + 1;
        fly_assistant_event_t ev = {
            .kind = FLY_AEV_THINKING_DELTA,
            .content_index = bi,
            .delta = turn.thinking_delta,
            .partial = &msg,
        };
        sink(&ev, sink_ctx);
        ++bi;
    }

    if (turn.text_delta != nullptr) {
        msg.content[bi].kind = FLY_CONTENT_TEXT;
        msg.content[bi].as.text.text = fly_heap_strdup(turn.text_delta);
        msg.content_len = bi + 1;
        fly_assistant_event_t ev = {
            .kind = FLY_AEV_TEXT_DELTA,
            .content_index = bi,
            .delta = turn.text_delta,
            .partial = &msg,
        };
        sink(&ev, sink_ctx);
        ++bi;
    }

    for (size_t t = 0; t < turn.tool_count; ++t) {
        msg.content[bi].kind = FLY_CONTENT_TOOL_CALL;
        msg.content[bi].as.tool_call.id = fly_heap_strdup(turn.tool_ids[t]);
        msg.content[bi].as.tool_call.name = fly_heap_strdup(turn.tool_names[t]);
        msg.content[bi].as.tool_call.args_json = fly_heap_strdup(turn.tool_args[t]);
        msg.content_len = bi + 1;

        fly_assistant_event_t ts = {
            .kind = FLY_AEV_TOOLCALL_START,
            .content_index = bi,
            .tool_call_id = turn.tool_ids[t],
            .tool_name = turn.tool_names[t],
            .partial = &msg,
        };
        fly_assistant_event_t td = {
            .kind = FLY_AEV_TOOLCALL_DELTA,
            .content_index = bi,
            .delta = turn.tool_args[t],
            .partial = &msg,
        };
        fly_assistant_event_t te = {
            .kind = FLY_AEV_TOOLCALL_END,
            .content_index = bi,
            .tool_call = &msg.content[bi].as.tool_call,
            .partial = &msg,
        };
        sink(&ts, sink_ctx);
        sink(&td, sink_ctx);
        sink(&te, sink_ctx);
        ++bi;
    }

    msg.stop_reason = turn.reason;
    msg.usage = turn.usage;
    if (turn.error_msg != nullptr) {
        msg.error_message = fly_heap_strdup(turn.error_msg);
    }
    fly_assistant_event_t done = {
        .kind = (turn.reason == FLY_STOP_ERROR || turn.reason == FLY_STOP_ABORTED) ? FLY_AEV_ERROR : FLY_AEV_DONE,
        .final_msg = &msg,
        .reason = turn.reason,
        .usage = turn.usage,
    };
    sink(&done, sink_ctx);
    fly_message_free(&msg);
    return FLY_OK;
}

typedef struct {
    size_t text_deltas;
    size_t thinking_deltas;
    size_t toolcall_deltas;
    size_t tool_end_count;
    char   tool_end_order[8][32];
    size_t tool_result_msg_count;
    char   tool_result_msg_order[8][32];
    size_t turn_ends;
    size_t agent_ends;
} event_log_t;

static void record_event(const fly_agent_event_t *ev, void *ctx) {
    event_log_t *log = (event_log_t *)ctx;
    switch (ev->kind) {
        case FLY_AGENT_EV_MESSAGE_UPDATE:
            if (ev->assistant_event != nullptr) {
                if (ev->assistant_event->kind == FLY_AEV_TEXT_DELTA) ++log->text_deltas;
                if (ev->assistant_event->kind == FLY_AEV_THINKING_DELTA) ++log->thinking_deltas;
                if (ev->assistant_event->kind == FLY_AEV_TOOLCALL_DELTA) ++log->toolcall_deltas;
            }
            break;
        case FLY_AGENT_EV_TOOL_EXEC_END:
            if (log->tool_end_count < 8 && ev->tool_call_id != nullptr) {
                snprintf(log->tool_end_order[log->tool_end_count++], 32, "%s", ev->tool_call_id);
            }
            break;
        case FLY_AGENT_EV_MESSAGE_END:
            if (ev->message != nullptr && ev->message->role == FLY_ROLE_TOOL_RESULT &&
                log->tool_result_msg_count < 8 && ev->message->tool_call_id != nullptr) {
                snprintf(log->tool_result_msg_order[log->tool_result_msg_count++], 32, "%s", ev->message->tool_call_id);
            }
            break;
        case FLY_AGENT_EV_TURN_END:
            ++log->turn_ends;
            break;
        case FLY_AGENT_EV_END:
            ++log->agent_ends;
            break;
        default:
            break;
    }
}

typedef struct {
    _Atomic int call_count;
    _Atomic int active;
    _Atomic int max_active;
    bool        set_terminate;
} tool_probe_t;

static fly_status_t sleep_tool_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    tool_probe_t *p = (tool_probe_t *)ctx->tool_ctx;
    p->call_count += 1;
    int now_active = ++p->active;
    int prev_max = atomic_load(&p->max_active);
    while (now_active > prev_max && !atomic_compare_exchange_weak(&p->max_active, &prev_max, now_active)) {
        /* update high water mark */
    }

    const fly_json_t *ms_node = fly_json_obj_get(ctx->args, "ms");
    unsigned ms = (ms_node != nullptr && ms_node->kind == FLY_JSON_NUMBER) ? (unsigned)ms_node->as.number : 0;
    sleep_ms(ms);
    --p->active;

    char buf[64];
    snprintf(buf, sizeof(buf), "slept %u", ms);
    fly_status_t st = fly_tool_result_set_text(out, buf, false);
    out->terminate = p->set_terminate;
    return st;
}

static fly_model_t mock_model(void) {
    return (fly_model_t){
        .id = "faux-1",
        .name = "Faux 1",
        .api = "faux",
        .provider = "faux",
        .base_url = "",
        .reasoning = true,
        .context_window = 128000,
        .max_tokens = 4096,
    };
}

static void test_agent_streaming_and_length_truncation(void) {
    /* 1. Text + thinking delta streaming */
    faux_turn_t t1[] = {
        {
            .reason = FLY_STOP_STOP,
            .thinking_delta = "pondering",
            .text_delta = "hello world",
            .usage = { .input = 10, .output = 5, .total_tokens = 15 },
        },
    };
    faux_provider_t fp = { .turns = t1, .turn_count = 1 };
    event_log_t log = {};
    fly_agent_config_t cfg = {
        .model = mock_model(),
        .thinking_level = FLY_THINKING_HIGH,
        .stream_fn = faux_stream,
        .stream_ctx = &fp,
    };
    fly_agent_t agent;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    fly_agent_subscribe(&agent, record_event, &log);
    CHECK(fly_agent_prompt_text(&agent, "hi") == FLY_OK);
    CHECK(log.thinking_deltas == 1);
    CHECK(log.text_deltas == 1);
    CHECK(log.turn_ends == 1);
    CHECK(log.agent_ends == 1);
    fly_agent_destroy(&agent);

    /* 2. LENGTH truncation safety: tool MUST NOT execute */
    tool_probe_t probe = {};
    fly_agent_tool_t tools[] = {
        {
            .name = "sleeper",
            .label = "Sleeper",
            .description = "Sleep for ms",
            .parameters_json = "{\"type\":\"object\",\"properties\":{\"ms\":{\"type\":\"integer\"}}}",
            .execute = sleep_tool_exec,
            .tool_ctx = &probe,
        },
    };
    faux_turn_t t2[] = {
        {
            .reason = FLY_STOP_LENGTH,
            .tool_ids = { "call_trunc" },
            .tool_names = { "sleeper" },
            .tool_args = { "{\"ms\":1}" },
            .tool_count = 1,
        },
        { .reason = FLY_STOP_STOP, .text_delta = "re-issued after truncation" },
    };
    faux_provider_t fp2 = { .turns = t2, .turn_count = 2 };
    event_log_t log2 = {};
    cfg.stream_ctx = &fp2;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    fly_agent_subscribe(&agent, record_event, &log2);
    CHECK(fly_agent_prompt_text(&agent, "run") == FLY_OK);
    CHECK(probe.call_count == 0);
    CHECK(log2.tool_result_msg_count == 1);
    CHECK(fp2.calls == 2); /* loop feeds truncation error back to the model */
    /* Second-to-last message is the error tool result mentioning output token limit. */
    const fly_message_t *tr = &agent.messages[agent.messages_len - 2];
    CHECK(tr->role == FLY_ROLE_TOOL_RESULT && tr->is_error);
    CHECK(strstr(tr->content[0].as.text.text, "output token limit") != nullptr);
    fly_agent_destroy(&agent);
}

static void test_agent_parallel_order_and_sequential_override(void) {
    /* Parallel: call_slow (120ms) starts first, call_fast (10ms) finishes first.
     * tool_execution_end MUST be completion order (call_fast, call_slow),
     * toolResult messages MUST be source order (call_slow, call_fast).
     * Also tests string->integer coercion ("120" -> 120, "10" -> 10). */
    tool_probe_t probe = {};
    fly_agent_tool_t tools[] = {
        {
            .name = "sleeper",
            .label = "Sleeper",
            .description = "Sleep",
            .parameters_json = "{\"type\":\"object\",\"required\":[\"ms\"],\"properties\":{\"ms\":{\"type\":\"integer\"}}}",
            .execute = sleep_tool_exec,
            .tool_ctx = &probe,
        },
    };
    faux_turn_t turns[] = {
        {
            .reason = FLY_STOP_TOOL_USE,
            .tool_ids = { "call_slow", "call_fast" },
            .tool_names = { "sleeper", "sleeper" },
            .tool_args = { "{\"ms\":\"120\"}", "{\"ms\":\"10\"}" },
            .tool_count = 2,
        },
        { .reason = FLY_STOP_STOP, .text_delta = "all done" },
    };
    faux_provider_t fp = { .turns = turns, .turn_count = 2 };
    event_log_t log = {};
    fly_agent_config_t cfg = {
        .model = mock_model(),
        .tool_execution = FLY_TOOL_EXEC_PARALLEL,
        .stream_fn = faux_stream,
        .stream_ctx = &fp,
    };
    fly_agent_t agent;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    fly_agent_subscribe(&agent, record_event, &log);
    CHECK(fly_agent_prompt_text(&agent, "parallel") == FLY_OK);

    CHECK(probe.call_count == 2);
    CHECK(probe.max_active == 2);
    CHECK(strcmp(log.tool_end_order[0], "call_fast") == 0);
    CHECK(strcmp(log.tool_end_order[1], "call_slow") == 0);
    CHECK(strcmp(log.tool_result_msg_order[0], "call_slow") == 0);
    CHECK(strcmp(log.tool_result_msg_order[1], "call_fast") == 0);
    CHECK(fp.saw_tool_added_events == 1);
    fly_agent_destroy(&agent);

    /* Sequential override on tool prevents concurrent execution. */
    tool_probe_t sprobe = {};
    tools[0].tool_ctx = &sprobe;
    tools[0].has_execution_mode = true;
    tools[0].execution_mode = FLY_TOOL_EXEC_SEQUENTIAL;
    faux_provider_t fp2 = { .turns = turns, .turn_count = 2 };
    event_log_t log2 = {};
    cfg.stream_ctx = &fp2;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    fly_agent_subscribe(&agent, record_event, &log2);
    CHECK(fly_agent_prompt_text(&agent, "seq") == FLY_OK);
    CHECK(sprobe.max_active == 1);
    CHECK(strcmp(log2.tool_end_order[0], "call_slow") == 0);
    CHECK(strcmp(log2.tool_end_order[1], "call_fast") == 0);
    fly_agent_destroy(&agent);
}

typedef struct {
    int  finish_calls;
    bool request_continue_once;
} hook_state_t;

static fly_status_t block_second_before(
    const fly_tool_call_t    *tc,
    const fly_json_t         *args,
    fly_before_tool_result_t *out,
    void                     *ctx
) {
    (void)args;
    (void)ctx;
    if (strcmp(tc->id, "call_block") == 0) {
        out->block = true;
        out->reason = fly_heap_strdup("blocked by policy");
        out->terminate = true;
    }
    return FLY_OK;
}

static fly_turn_decision_t finish_hook(
    const fly_message_t *assistant_msg,
    const fly_message_t *tool_results,
    size_t               tool_results_len,
    void                *ctx
) {
    (void)assistant_msg;
    (void)tool_results;
    (void)tool_results_len;
    hook_state_t *hs = (hook_state_t *)ctx;
    hs->finish_calls++;
    if (hs->request_continue_once && hs->finish_calls == 1) {
        return FLY_TURN_DECISION_CONTINUE;
    }
    return FLY_TURN_DECISION_NONE;
}

static void test_hooks_queues_continue_and_tool_deltas(void) {
    /* 1. All-terminate batch stops loop without second LLM turn; blocked result emits error. */
    tool_probe_t probe = { .set_terminate = true };
    fly_agent_tool_t tools[] = {
        {
            .name = "t",
            .label = "T",
            .description = "T",
            .parameters_json = "{\"type\":\"object\"}",
            .execute = sleep_tool_exec,
            .tool_ctx = &probe,
        },
    };
    faux_turn_t turns[] = {
        {
            .reason = FLY_STOP_TOOL_USE,
            .tool_ids = { "call_ok", "call_block" },
            .tool_names = { "t", "t" },
            .tool_args = { "{}", "{}" },
            .tool_count = 2,
        },
        { .reason = FLY_STOP_STOP, .text_delta = "should not run" },
    };
    faux_provider_t fp = { .turns = turns, .turn_count = 2 };
    fly_agent_config_t cfg = {
        .model = mock_model(),
        .stream_fn = faux_stream,
        .stream_ctx = &fp,
        .hooks = { .before_tool_call = block_second_before },
    };
    fly_agent_t agent;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    CHECK(fly_agent_prompt_text(&agent, "go") == FLY_OK);
    CHECK(fp.calls == 1); /* terminated after batch */
    CHECK(probe.call_count == 1); /* second call was blocked */
    fly_agent_destroy(&agent);

    /* 2. finish_turn CONTINUE + steering + follow-up + tool removal delta */
    hook_state_t hs = { .request_continue_once = true };
    faux_turn_t qturns[] = {
        { .reason = FLY_STOP_STOP, .text_delta = "turn1" },
        { .reason = FLY_STOP_STOP, .text_delta = "turn2" },
        { .reason = FLY_STOP_STOP, .text_delta = "turn3" },
    };
    faux_provider_t fp2 = { .turns = qturns, .turn_count = 3 };
    fly_agent_config_t cfg2 = {
        .model = mock_model(),
        .steering_mode = FLY_QUEUE_ONE_AT_A_TIME,
        .follow_up_mode = FLY_QUEUE_ALL,
        .stream_fn = faux_stream,
        .stream_ctx = &fp2,
        .hooks = { .ctx = &hs, .finish_turn = finish_hook },
    };
    CHECK(fly_agent_init(&agent, &cfg2) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    fly_message_t sm = {};
    fly_message_t fm = {};
    CHECK(fly_message_init_user_text(&sm, "STEER now", fly_now_ms()) == FLY_OK);
    CHECK(fly_message_init_user_text(&fm, "FOLLOWUP later", fly_now_ms()) == FLY_OK);
    CHECK(fly_agent_follow_up(&agent, &fm) == FLY_OK);
    fly_message_free(&fm);
    CHECK(fly_agent_prompt_text(&agent, "start") == FLY_OK);
    CHECK(fp2.calls == 2); /* initial + follow-up (continue satisfied by follow-up) */

    /* Remove tool and queue steering message -> verifies tools_removed delta & steering delivery. */
    CHECK(fly_agent_set_tools(&agent, nullptr, 0) == FLY_OK);
    CHECK(fly_agent_steer(&agent, &sm) == FLY_OK);
    fly_message_free(&sm);
    CHECK(fly_agent_prompt_text(&agent, "after-removal") == FLY_OK);
    CHECK(fp2.saw_steering_text);
    CHECK(fp2.saw_tool_removed_events == 1);
    fly_agent_destroy(&agent);
}

static void *abort_agent_thread(void *arg) {
    fly_agent_t *agent = (fly_agent_t *)arg;
    sleep_ms(30);
    fly_agent_abort(agent);
    return nullptr;
}

static void test_agent_abort(void) {
    faux_turn_t turns[] = {
        { .reason = FLY_STOP_STOP, .wait_cancel = true, .text_delta = "never" },
    };
    faux_provider_t fp = { .turns = turns, .turn_count = 1 };
    fly_agent_config_t cfg = {
        .model = mock_model(),
        .stream_fn = faux_stream,
        .stream_ctx = &fp,
    };
    fly_agent_t agent;
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    pthread_t th;
    CHECK(pthread_create(&th, nullptr, abort_agent_thread, &agent) == 0);
    CHECK(fly_agent_prompt_text(&agent, "wait") == FLY_OK);
    pthread_join(th, nullptr);
    const fly_message_t *last = &agent.messages[agent.messages_len - 1];
    CHECK(last->role == FLY_ROLE_ASSISTANT && last->stop_reason == FLY_STOP_ABORTED);
    fly_agent_destroy(&agent);
}

typedef struct {
    fly_agent_t *agent;
    int          calls;
    int          forced;
    int          compact_on_call;
    bool         compact_on_force;
    const char  *summary;
} prepare_probe_t;

static bool prepare_probe_hook(void *ctx, bool force) {
    prepare_probe_t *p = (prepare_probe_t *)ctx;
    p->calls++;
    if (force) p->forced++;
    bool compact = (p->compact_on_force && force) || (p->compact_on_call == p->calls);
    if (!compact) return false;
    fly_message_t compacted = {};
    if (fly_message_init_user_text(&compacted, p->summary, fly_now_ms()) != FLY_OK) return false;
    bool ok = fly_agent_replace_messages(p->agent, &compacted, 1) == FLY_OK;
    fly_message_free(&compacted);
    return ok;
}

static void test_prepare_context_meter_and_overflow_retry(void) {
    tool_probe_t tool_probe = {};
    fly_agent_tool_t tools[] = {
        {
            .name = "probe",
            .label = "Probe",
            .description = "Probe tool",
            .parameters_json = "{\"type\":\"object\"}",
            .execute = sleep_tool_exec,
            .tool_ctx = &tool_probe,
        },
    };

    /* 1. prepare_context runs before every model call; a mid-loop rewrite keeps the
     * system prompt and tool declarations; the meter is request-only. */
    faux_turn_t turns[] = {
        {
            .reason = FLY_STOP_TOOL_USE,
            .tool_ids = { "call_1" },
            .tool_names = { "probe" },
            .tool_args = { "{}" },
            .tool_count = 1,
            .usage = { .input = 100, .output = 20, .total_tokens = 120 },
        },
        {
            .reason = FLY_STOP_STOP,
            .text_delta = "final answer",
            .usage = { .input = 200, .output = 30, .total_tokens = 230 },
        },
    };
    faux_provider_t fp = { .turns = turns, .turn_count = 2 };
    fly_agent_t agent;
    prepare_probe_t pp = { .agent = &agent, .compact_on_call = 2, .summary = "condensed history" };
    fly_agent_config_t cfg = {
        .model = mock_model(),
        .system_prompt = "SYSTEM PROMPT",
        .stream_fn = faux_stream,
        .stream_ctx = &fp,
        .hooks = {
            .ctx = &pp,
            .meter_line = test_meter_line_hook,
            .prepare_context = prepare_probe_hook,
        },
    };
    CHECK(fly_agent_init(&agent, &cfg) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    CHECK(fly_agent_prompt_text(&agent, "start") == FLY_OK);

    CHECK(fp.calls == 2 && pp.calls == 2 && pp.forced == 0);
    CHECK(fp.seen_meter[0] == 1 && fp.seen_meter[1] == 1);
    CHECK(fp.seen_tool_decls[0] >= 1 && fp.seen_tool_decls[1] >= 1);
    CHECK(strstr(fp.seen[0], "SYSTEM PROMPT") != nullptr && strstr(fp.seen[0], "start") != nullptr);
    CHECK(strstr(fp.seen[0], "[meter] call 1") != nullptr);
    CHECK(strstr(fp.seen[1], "SYSTEM PROMPT") != nullptr &&
          strstr(fp.seen[1], "condensed history") != nullptr &&
          strstr(fp.seen[1], "start") == nullptr);
    bool meter_stored = false, has_summary = false;
    for (size_t i = 0; i < agent.messages_len; i++) {
        const fly_message_t *m = &agent.messages[i];
        for (size_t c = 0; c < m->content_len; c++) {
            if (m->content[c].kind == FLY_CONTENT_TEXT && m->content[c].as.text.text != nullptr) {
                if (strstr(m->content[c].as.text.text, "[meter]") != nullptr) meter_stored = true;
                if (strcmp(m->content[c].as.text.text, "condensed history") == 0) has_summary = true;
            }
        }
    }
    CHECK(!meter_stored && has_summary);
    const fly_message_t *last = &agent.messages[agent.messages_len - 1];
    CHECK(last->role == FLY_ROLE_ASSISTANT && last->stop_reason == FLY_STOP_STOP &&
          last->content_len > 0 && strcmp(last->content[0].as.text.text, "final answer") == 0);
    fly_agent_destroy(&agent);

    /* 2. A context-overflow error before streaming forces one compaction and retries once. */
    faux_turn_t overflow_turns[] = {
        {
            .reason = FLY_STOP_ERROR,
            .fail_before_start = true,
            .error_msg = "HTTP 400: prompt is too long: 210000 tokens > 200000 maximum",
        },
        {
            .reason = FLY_STOP_STOP,
            .text_delta = "recovered",
            .usage = { .input = 50, .output = 7, .total_tokens = 57 },
        },
    };
    faux_provider_t fp2 = { .turns = overflow_turns, .turn_count = 2 };
    prepare_probe_t pp2 = { .agent = &agent, .compact_on_force = true, .summary = "compacted before retry" };
    fly_agent_config_t cfg2 = {
        .model = mock_model(),
        .system_prompt = "SYSTEM PROMPT 2",
        .stream_fn = faux_stream,
        .stream_ctx = &fp2,
        .hooks = {
            .ctx = &pp2,
            .meter_line = test_meter_line_hook,
            .prepare_context = prepare_probe_hook,
        },
    };
    CHECK(fly_agent_init(&agent, &cfg2) == FLY_OK);
    CHECK(fly_agent_set_tools(&agent, tools, 1) == FLY_OK);
    CHECK(fly_agent_prompt_text(&agent, "second try") == FLY_OK);

    CHECK(fp2.calls == 2 && pp2.calls == 2 && pp2.forced == 1);
    CHECK(fp2.seen_meter[0] == 1 && fp2.seen_meter[1] == 1);
    CHECK(fp2.seen_tool_decls[0] >= 1 && fp2.seen_tool_decls[1] >= 1);
    CHECK(strstr(fp2.seen[1], "SYSTEM PROMPT 2") != nullptr &&
          strstr(fp2.seen[1], "compacted before retry") != nullptr &&
          strstr(fp2.seen[1], "second try") == nullptr);
    CHECK(agent.error_message == nullptr);
    last = &agent.messages[agent.messages_len - 1];
    CHECK(last->role == FLY_ROLE_ASSISTANT && last->stop_reason == FLY_STOP_STOP &&
          last->content_len > 0 && strcmp(last->content[0].as.text.text, "recovered") == 0);
    fly_agent_destroy(&agent);
}

int main(void) {
    test_arena_and_str();
    test_map();
    test_cancel_and_ids();
    test_json_and_u2028();
    test_schema_validation_and_coercion();
    test_trace_sha256_vectors();
    test_agent_streaming_and_length_truncation();
    test_agent_parallel_order_and_sequential_override();
    test_hooks_queues_continue_and_tool_deltas();
    test_agent_abort();
    test_prepare_context_meter_and_overflow_retry();

    if (g_failures > 0) {
        fprintf(stderr, "[M1] FAILED (%d failures)\n", g_failures);
        return 1;
    }
    puts("[M1] ALL TESTS PASSED");
    return 0;
}
