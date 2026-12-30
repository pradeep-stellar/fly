#define _XOPEN_SOURCE 700

#include "fly/allow.h"
#include "fly/guardrails.h"
#include "fly/prompt.h"
#include "fly/store.h"
#include "fly/toml.h"
#include "fly/tools.h"
#include "fly/trace.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++g_failures;                                                                   \
            return;                                                                         \
        }                                                                                   \
    } while (0)

static void test_toml(void) {
    const char *src =
        "# Global fly config\n"
        "default_model = \"claude-sonnet-4-5\" # inline comment\n"
        "quiet = true\n"
        "\n"
        "[compaction]\n"
        "enabled = true\n"
        "reserve_tokens = 16_384\n"
        "ratio = 0.85\n"
        "tools = ['read', \"edit\", 'write']\n";
    fly_toml_doc_t doc;
    char err[128];
    CHECK(fly_toml_parse(&doc, src, strlen(src), err, sizeof(err)) == FLY_OK);
    CHECK(strcmp(fly_toml_get_str(&doc, "default_model", ""), "claude-sonnet-4-5") == 0);
    CHECK(fly_toml_get_bool(&doc, "quiet", false) == true);
    CHECK(fly_toml_get_bool(&doc, "compaction.enabled", false) == true);
    CHECK(fly_toml_get_int(&doc, "compaction.reserve_tokens", 0) == 16384);
    CHECK(fly_toml_get_float(&doc, "compaction.ratio", 0.0) > 0.84);
    const fly_toml_val_t *arr = fly_toml_get(&doc, "compaction.tools");
    CHECK(arr != nullptr && arr->kind == FLY_TOML_ARRAY && arr->as.array.len == 3);
    CHECK(strcmp(arr->as.array.items[1].as.string.ptr, "edit") == 0);
    fly_toml_destroy(&doc);

    /* Reject malformed line. */
    CHECK(fly_toml_parse(&doc, "bad line without equals\n", 24, err, sizeof(err)) == FLY_ERR_PARSE);
}

static void test_sqlite_store_tree_compaction_fts_blobs(void) {
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);

    fly_session_record_t sess = {};
    CHECK(fly_store_session_create(store, "/tmp/repo", "sess-1", nullptr, &sess) == FLY_OK);
    CHECK(fly_store_session_set_name(store, "sess-1", "Auth refactor") == FLY_OK);

    fly_session_record_t latest = {};
    CHECK(fly_store_session_latest_for_cwd(store, "/tmp/repo", &latest) == FLY_OK);
    CHECK(strcmp(latest.id, "sess-1") == 0 && strcmp(latest.name, "Auth refactor") == 0);

    /* Build a branch: e1(user) -> e2(assistant) -> e3(user kept) -> e4(compaction) -> e5(assistant) -> e6(context_edit omit e3) */
    fly_entry_record_t e1 = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .text_body = fly_heap_strdup("old question about mbedtls") };
    snprintf(e1.id, sizeof(e1.id), "e1"); snprintf(e1.session_id, sizeof(e1.session_id), "sess-1");
    CHECK(fly_store_entry_append(store, &e1) == FLY_OK); fly_entry_record_free(&e1);

    fly_entry_record_t e2 = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_ASSISTANT, .text_body = fly_heap_strdup("old answer about bearssl") };
    snprintf(e2.id, sizeof(e2.id), "e2"); snprintf(e2.session_id, sizeof(e2.session_id), "sess-1"); snprintf(e2.parent_id, sizeof(e2.parent_id), "e1");
    CHECK(fly_store_entry_append(store, &e2) == FLY_OK); fly_entry_record_free(&e2);

    fly_entry_record_t e3 = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .text_body = fly_heap_strdup("kept question about sqlite fts5") };
    snprintf(e3.id, sizeof(e3.id), "e3"); snprintf(e3.session_id, sizeof(e3.session_id), "sess-1"); snprintf(e3.parent_id, sizeof(e3.parent_id), "e2");
    CHECK(fly_store_entry_append(store, &e3) == FLY_OK); fly_entry_record_free(&e3);

    fly_entry_record_t e4 = {
        .kind = FLY_ENTRY_COMPACTION,
        .first_kept_entry_id = fly_heap_strdup("e3"),
        .tokens_before = 45000,
        .text_body = fly_heap_strdup("summary of earlier mbedtls talk"),
    };
    snprintf(e4.id, sizeof(e4.id), "e4"); snprintf(e4.session_id, sizeof(e4.session_id), "sess-1"); snprintf(e4.parent_id, sizeof(e4.parent_id), "e3");
    CHECK(fly_store_entry_append(store, &e4) == FLY_OK); fly_entry_record_free(&e4);

    fly_entry_record_t e5 = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_ASSISTANT, .text_body = fly_heap_strdup("post compaction reply") };
    snprintf(e5.id, sizeof(e5.id), "e5"); snprintf(e5.session_id, sizeof(e5.session_id), "sess-1"); snprintf(e5.parent_id, sizeof(e5.parent_id), "e4");
    CHECK(fly_store_entry_append(store, &e5) == FLY_OK); fly_entry_record_free(&e5);

    /* Branch before context_edit should see: [e4(compaction), e3, e5]. */
    fly_entry_record_t *ctx = nullptr;
    size_t ctx_len = 0;
    CHECK(fly_store_build_context_entries(store, "sess-1", nullptr, &ctx, &ctx_len) == FLY_OK);
    CHECK(ctx_len == 3);
    CHECK(strcmp(ctx[0].id, "e4") == 0 && strcmp(ctx[1].id, "e3") == 0 && strcmp(ctx[2].id, "e5") == 0);
    fly_entry_record_array_free(ctx, ctx_len);

    /* Omit e3 via context_edit -> active context becomes [e4, e5]. */
    fly_entry_record_t e6 = { .kind = FLY_ENTRY_CONTEXT_EDIT, .target_id = fly_heap_strdup("e3"), .text_body = nullptr };
    snprintf(e6.id, sizeof(e6.id), "e6"); snprintf(e6.session_id, sizeof(e6.session_id), "sess-1"); snprintf(e6.parent_id, sizeof(e6.parent_id), "e5");
    CHECK(fly_store_entry_append(store, &e6) == FLY_OK); fly_entry_record_free(&e6);

    CHECK(fly_store_build_context_entries(store, "sess-1", nullptr, &ctx, &ctx_len) == FLY_OK);
    CHECK(ctx_len == 2);
    CHECK(strcmp(ctx[0].id, "e4") == 0 && strcmp(ctx[1].id, "e5") == 0);
    fly_entry_record_array_free(ctx, ctx_len);

    /* FTS5 search still finds old pre-compaction entry e1! */
    fly_fts_hit_t *hits = nullptr;
    size_t hit_n = 0;
    CHECK(fly_store_search_fts(store, "sqlite", 10, &hits, &hit_n) == FLY_OK);
    CHECK(hit_n == 1 && strcmp(hits[0].entry_id, "e3") == 0);
    free(hits);

    /* Raw binary blob put/get + deduplication. */
    const uint8_t img[8] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a };
    char sha1[65], sha2[65];
    CHECK(fly_store_blob_put(store, "image/png", img, sizeof(img), sha1) == FLY_OK);
    CHECK(fly_store_blob_put(store, "image/png", img, sizeof(img), sha2) == FLY_OK);
    CHECK(strcmp(sha1, sha2) == 0);
    char *mime = nullptr;
    uint8_t *got_blob = nullptr;
    size_t got_len = 0;
    CHECK(fly_store_blob_get(store, sha1, &mime, &got_blob, &got_len) == FLY_OK);
    CHECK(strcmp(mime, "image/png") == 0 && got_len == sizeof(img) && memcmp(got_blob, img, sizeof(img)) == 0);
    free(mime); free(got_blob);

    /* Project trust & auth in SQLite. */
    char dec[16];
    CHECK(fly_store_trust_get(store, "/tmp/repo", dec) == FLY_OK && strcmp(dec, "undecided") == 0);
    CHECK(fly_store_trust_set(store, "/tmp/repo", "yes") == FLY_OK);
    CHECK(fly_store_trust_get(store, "/tmp/repo", dec) == FLY_OK && strcmp(dec, "yes") == 0);

    CHECK(fly_store_auth_set(store, "anthropic", "api_key", "sk-sqlite-123") == FLY_OK);
    char *sec = nullptr;
    CHECK(fly_store_auth_get(store, "anthropic", &sec) == FLY_OK && strcmp(sec, "sk-sqlite-123") == 0);
    free(sec);
    CHECK(fly_store_auth_del(store, "anthropic") == FLY_OK);
    CHECK(fly_store_auth_get(store, "anthropic", &sec) == FLY_ERR_NOT_FOUND);

    /* Explicit JSONL export. */
    fly_buf_t jl;
    fly_buf_init(&jl);
    CHECK(fly_store_export_jsonl(store, "sess-1", &jl) == FLY_OK);
    CHECK(strstr(jl.data, "\"type\":\"session\",\"version\":3") != nullptr);
    CHECK(strstr(jl.data, "\"type\":\"compaction\"") != nullptr);
    fly_buf_free(&jl);

    fly_store_close(store);
}

static void test_truncation_prompt_and_compaction(void) {
    /* Head truncation by lines. */
    fly_trunc_result_t tr;
    const char *five_lines = "l1\nl2\nl3\nl4\nl5\n";
    CHECK(fly_truncate_head(five_lines, strlen(five_lines), 3, 1024, &tr) == FLY_OK);
    CHECK(tr.truncated && tr.truncated_by_lines && tr.output_lines == 3 && strcmp(tr.content, "l1\nl2\nl3") == 0);
    fly_trunc_result_free(&tr);

    /* Tail truncation by lines. */
    CHECK(fly_truncate_tail(five_lines, strlen(five_lines), 2, 1024, &tr) == FLY_OK);
    CHECK(tr.truncated && tr.truncated_by_lines && tr.output_lines == 2 && strcmp(tr.content, "l4\nl5") == 0);
    fly_trunc_result_free(&tr);

    /* Prompt sections + diff */
    const char *names[] = { "read", "write" };
    const char *snips[] = { "Read files", "Write files" };
    fly_prompt_input_t in1 = { .cwd = "/repo", .tool_names = names, .tool_snippets = snips, .tools_len = 2, .model_id = "m1", .model_provider = "anthropic" };
    fly_prompt_section_list_t s1, s2, patch;
    CHECK(fly_prompt_build_sections(&in1, &s1) == FLY_OK);
    in1.cwd = "/repo2";
    in1.project_context = "Always write C23.";
    CHECK(fly_prompt_build_sections(&in1, &s2) == FLY_OK);
    CHECK(fly_prompt_diff_sections(&s1, &s2, &patch) == FLY_OK);
    CHECK(patch.len == 2); /* cwd changed + project_context added */
    fly_prompt_sections_free(&s1);
    fly_prompt_sections_free(&s2);
    fly_prompt_sections_free(&patch);
}

static fly_status_t run_tool_helper(fly_agent_tool_t *t, const char *args_json, fly_tool_result_t *out) {
    fly_arena_t arena;
    fly_arena_init(&arena, 4096u);
    fly_json_t *args = nullptr;
    char err[64];
    fly_status_t st = fly_json_parse(&arena, args_json, strlen(args_json), &args, err, sizeof(err));
    if (st != FLY_OK) { fly_arena_destroy(&arena); return st; }
    fly_cancel_t cancel;
    (void)fly_cancel_init(&cancel);
    fly_tool_exec_ctx_t ctx = {
        .tool_call_id = "tc",
        .tool_name = t->name,
        .args = args,
        .arena = &arena,
        .cancel = &cancel,
        .tool_ctx = t->tool_ctx,
    };
    st = t->execute(&ctx, out);
    fly_cancel_destroy(&cancel);
    fly_arena_destroy(&arena);
    return st;
}

#ifdef __APPLE__
static bool say_yes(void *owner, const char *call_id, const fly_json_t *args) {
    (void)call_id;
    ++*(int *)owner;
    return args != nullptr;
}

static fly_status_t run_tool_sandboxed(fly_agent_tool_t *t, const char *args_json, fly_tool_result_t *out) {
    fly_arena_t arena;
    fly_arena_init(&arena, 4096u);
    fly_json_t *args = nullptr;
    char err[64];
    fly_status_t st = fly_json_parse(&arena, args_json, strlen(args_json), &args, err, sizeof(err));
    if (st != FLY_OK) { fly_arena_destroy(&arena); return st; }
    fly_cancel_t cancel;
    (void)fly_cancel_init(&cancel);
    fly_tool_exec_ctx_t ctx = {
        .tool_call_id = "tc",
        .tool_name = t->name,
        .args = args,
        .arena = &arena,
        .cancel = &cancel,
        .tool_ctx = t->tool_ctx,
        .sandbox = true,
    };
    st = t->execute(&ctx, out);
    fly_cancel_destroy(&cancel);
    fly_arena_destroy(&arena);
    return st;
}
#endif

typedef struct script_parallel_arg {
    fly_agent_tool_t *tool;
    const char       *src_json;
    const char       *expect;
    bool              ok;
} script_parallel_arg_t;

static void *run_script_parallel(void *p) {
    script_parallel_arg_t *a = (script_parallel_arg_t *)p;
    fly_tool_result_t r = {};
    if (run_tool_helper(a->tool, a->src_json, &r) == FLY_OK && !r.is_error &&
        r.content_len > 0 && r.content[0].as.text.text != nullptr &&
        strstr(r.content[0].as.text.text, a->expect) != nullptr) {
        a->ok = true;
    }
    fly_tool_result_free(&r);
    return nullptr;
}

static void test_builtin_tools(void) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "/tmp/fly_tools_%d_%llu", (int)getpid(), (unsigned long long)fly_monotonic_ms());
    CHECK(mkdir(tmp, 0700) == 0);

    fly_mutation_queue_t *mq = fly_mutation_queue_create();
    fly_tool_env_t env = { .cwd = tmp, .mutation_queue = mq };
    fly_agent_tool_t tw = fly_tool_write_make(&env);
    fly_agent_tool_t tr = fly_tool_read_make(&env);
    fly_agent_tool_t te = fly_tool_edit_make(&env);
    fly_agent_tool_t tb = fly_tool_bash_make(&env);
    fly_agent_tool_t ts = fly_tool_script_make(&env);
    CHECK(tb.description != nullptr && strstr(tb.description, "timeout") != nullptr &&
          strstr(tb.description, "120") != nullptr && strstr(tb.description, "detached") != nullptr);
    CHECK(strstr(tb.description, "/bin/sh") != nullptr && strstr(tb.description, "not bash") != nullptr);
    CHECK(ts.description != nullptr && strstr(ts.description, "timeout") != nullptr);

    fly_tool_result_t res = {};
    /* write nested file */
    CHECK(run_tool_helper(&tw, "{\"path\":\"sub/hello.txt\",\"content\":\"line1\\r\\nline2\\r\\nline3\\r\\n\"}", &res) == FLY_OK);
    CHECK(!res.is_error);
    fly_tool_result_free(&res);

    /* edit preserves CRLF and rejects non-unique/missing */
    CHECK(run_tool_helper(&te, "{\"path\":\"sub/hello.txt\",\"oldText\":\"missing\",\"newText\":\"x\"}", &res) == FLY_OK);
    CHECK(res.is_error);
    fly_tool_result_free(&res);

    CHECK(run_tool_helper(&te, "{\"path\":\"sub/hello.txt\",\"oldText\":\"line2\",\"newText\":\"LINE_TWO\"}", &res) == FLY_OK);
    CHECK(!res.is_error);
    fly_tool_result_free(&res);

    /* read with offset & limit */
    CHECK(run_tool_helper(&tr, "{\"path\":\"sub/hello.txt\",\"offset\":2,\"limit\":1}", &res) == FLY_OK);
    CHECK(!res.is_error);
    CHECK(strstr(res.content[0].as.text.text, "LINE_TWO") != nullptr);
    CHECK(strstr(res.content[0].as.text.text, "Use offset=3 to continue") != nullptr);
    fly_tool_result_free(&res);

    /* bash success & non-zero exit code */
    CHECK(run_tool_helper(&tb, "{\"command\":\"cat sub/hello.txt | grep LINE_TWO\"}", &res) == FLY_OK);
    CHECK(!res.is_error && strstr(res.content[0].as.text.text, "LINE_TWO") != nullptr);
    fly_tool_result_free(&res);

    CHECK(run_tool_helper(&tb, "{\"command\":\"exit 7\"}", &res) == FLY_OK);
    CHECK(res.is_error && strstr(res.content[0].as.text.text, "code 7") != nullptr);
    fly_tool_result_free(&res);

    /* bash timeout kills process group, and keeps what was printed */
    CHECK(run_tool_helper(&tb, "{\"command\":\"echo partial; sleep 10\",\"timeout\":0.15}", &res) == FLY_OK);
    CHECK(res.is_error && strstr(res.content[0].as.text.text, "timed out") != nullptr);
    CHECK(strstr(res.content[0].as.text.text, "partial") != nullptr);
    fly_tool_result_free(&res);

    {
        char sp[192];
        snprintf(sp, sizeof(sp), "%s/hi.c", tmp);
        FILE *sf = fopen(sp, "wb");
        CHECK(sf != nullptr);
        fputs("#include <stdio.h>\nint main(void){puts(\"{\\\"n\\\":1}\");return 0;}\n", sf);
        fclose(sf);
        CHECK(run_tool_helper(&ts, "{\"path\":\"hi.c\"}", &res) == FLY_OK);
        CHECK(!res.is_error && strstr(res.content[0].as.text.text, "\"ok\":true") != nullptr &&
              strstr(res.content[0].as.text.text, "\"json\"") != nullptr);
        fly_tool_result_free(&res);
        remove(sp);
    }

    /* script source + args */
    CHECK(run_tool_helper(&ts,
        "{\"source\":\"#include <stdio.h>\\nint main(int c,char**v){printf(\\\"arg=%s\\\\n\\\",c>1?v[1]:\\\"\\\");return 0;}\\n\","
        "\"args\":[\"hello_script\"]}", &res) == FLY_OK);
    CHECK(!res.is_error && strstr(res.content[0].as.text.text, "arg=hello_script") != nullptr);
    fly_tool_result_free(&res);

    /* script output is capped like bash and the outer result stays valid JSON */
    CHECK(run_tool_helper(&ts,
        "{\"source\":\"#include <stdio.h>\\nint main(void){for(int i=0;i<4000;i++)puts(\\\"line_of_output\\\");return 0;}\\n\"}", &res) == FLY_OK);
    CHECK(!res.is_error && strstr(res.content[0].as.text.text, "Output truncated") != nullptr);
    {
        fly_arena_t pa;
        fly_arena_init(&pa, 4096u);
        fly_json_t *parsed = nullptr;
        char json_err[64];
        CHECK(fly_json_parse(&pa, res.content[0].as.text.text, strlen(res.content[0].as.text.text), &parsed, json_err, sizeof(json_err)) == FLY_OK);
        CHECK(parsed != nullptr && parsed->kind == FLY_JSON_OBJECT);
        fly_arena_destroy(&pa);
    }
    fly_tool_result_free(&res);

    /* parallel script calls must not share temporary source or binary paths */
    {
        script_parallel_arg_t pa[2] = {
            { .tool = &ts, .expect = "parallel_A",
              .src_json = "{\"source\":\"#include <stdio.h>\\nint main(void){puts(\\\"parallel_A\\\");return 0;}\\n\"}" },
            { .tool = &ts, .expect = "parallel_B",
              .src_json = "{\"source\":\"#include <stdio.h>\\nint main(void){puts(\\\"parallel_B\\\");return 0;}\\n\"}" },
        };
        pthread_t th[2];
        for (int i = 0; i < 2; i++) CHECK(pthread_create(&th[i], nullptr, run_script_parallel, &pa[i]) == 0);
        for (int i = 0; i < 2; i++) CHECK(pthread_join(th[i], nullptr) == 0);
        CHECK(pa[0].ok && pa[1].ok);
    }

    /* SDK headers missing (no fly/script.h next to cwd or the binary): clear build hint, no compiler call. */
    {
        char saved_cwd[1024];
        CHECK(getcwd(saved_cwd, sizeof(saved_cwd)) != nullptr);
        CHECK(chdir(tmp) == 0);
        CHECK(run_tool_helper(&ts, "{\"source\":\"#include \\\"fly/script.h\\\"\\nint main(void){return 0;}\\n\"}", &res) == FLY_OK);
        CHECK(res.is_error && res.content_len > 0 && res.content[0].as.text.text != nullptr);
        CHECK(strstr(res.content[0].as.text.text, "not found") != nullptr);
        CHECK(strstr(res.content[0].as.text.text, "make script-lib") != nullptr);
        fly_tool_result_free(&res);
        CHECK(chdir(saved_cwd) == 0);
    }

#ifdef __APPLE__
    /* Confined: may write in the project, but not to git hooks, fly's own folder or outside. macOS cannot nest sandboxes. */
    if (system("/usr/bin/sandbox-exec -p '(version 1)(allow default)' /usr/bin/true 2>/dev/null") == 0) {
    char home[160], old_home[1024];
    snprintf(old_home, sizeof(old_home), "%s", getenv("HOME") != nullptr ? getenv("HOME") : "");
    snprintf(home, sizeof(home), "%s/home", tmp);
    char mk[512];
    snprintf(mk, sizeof(mk), "cd %s && mkdir -p home/.fly home/p/sub home/.ssh && echo k > home/.ssh/id_x && git init -q home/p && cd home/p && "
             "git -c user.name=a -c user.email=a@b.c commit -q --allow-empty -m x && git worktree add -q ../w 2>/dev/null", tmp);
    CHECK(system(mk) == 0);
    char proj[176];
    snprintf(proj, sizeof(proj), "%s/p/sub", home);
    env.cwd = proj;
    CHECK(setenv("HOME", home, 1) == 0);
    static const struct { const char *cmd; bool ok, worktree; } sb[] = {
        { "echo x > ../made", true, false },
        { "echo x > ../.git/hooks/pre-commit", false, false },
        { "echo x >> ../.git/config", false, false },
        { "echo x > ../../.fly/fly.db", false, false },
        { "ls ../../.fly", false, false },
        { "cat ../../.ssh/id_x", false, false },
        { "echo x > /usr/local/fly_sandbox_probe", false, false },
        { "launchctl list", false, false },
        { "echo x > made", true, true },
        { "echo x >> ../p/.git/config", false, true }, /* the main repo, found through the worktree */
    };
    for (size_t i = 0; i < sizeof(sb) / sizeof(sb[0]); i++) {
        snprintf(proj, sizeof(proj), "%s/%s", home, sb[i].worktree ? "w" : "p/sub");
        char err[64];
        fly_json_t *args = nullptr;
        char js[256];
        snprintf(js, sizeof(js), "{\"command\":\"%s\"}", sb[i].cmd);
        fly_arena_t ar;
        fly_cancel_t cn;
        fly_arena_init(&ar, 4096u);
        CHECK(fly_cancel_init(&cn) == FLY_OK);
        CHECK(fly_json_parse(&ar, js, strlen(js), &args, err, sizeof(err)) == FLY_OK);
        fly_tool_exec_ctx_t sc = { .args = args, .arena = &ar, .cancel = &cn, .tool_ctx = &env, .sandbox = true };
        CHECK(tb.execute(&sc, &res) == FLY_OK);
        if (res.is_error == sb[i].ok) fprintf(stderr, "sandbox case: %s\n%s\n", sb[i].cmd, res.content[0].as.text.text);
        CHECK(res.is_error != sb[i].ok);
        CHECK(sb[i].ok || strstr(res.content[0].as.text.text, "sandbox_allowed") != nullptr);
        fly_tool_result_free(&res);
        fly_cancel_destroy(&cn);
        fly_arena_destroy(&ar);
    }
    /* Asked once after a block, then it runs again with full access. */
    int asked = 0;
    env.ask_unconfined = say_yes;
    env.tls_ctx_owner = &asked;
    snprintf(proj, sizeof(proj), "%s/p/sub", home);
    fly_arena_t ra;
    fly_arena_init(&ra, 4096u);
    fly_cancel_t rc;
    CHECK(fly_cancel_init(&rc) == FLY_OK);
    fly_json_t *rj = nullptr;
    static const char rs[] = "{\"command\":\"cat ../../.ssh/id_x\"}";
    CHECK(fly_json_parse(&ra, rs, strlen(rs), &rj, nullptr, 0) == FLY_OK);
    fly_tool_exec_ctx_t rx = { .args = rj, .arena = &ra, .cancel = &rc, .tool_ctx = &env, .sandbox = true };
    CHECK(tb.execute(&rx, &res) == FLY_OK);
    CHECK(asked == 1 && !res.is_error && strncmp(res.content[0].as.text.text, "k", 1) == 0);
    fly_tool_result_free(&res);
    fly_cancel_destroy(&rc);
    fly_arena_destroy(&ra);

    /* script: same sandbox, same approval path, for both runtime reads and #include reads at compile time. */
    static const char script_read[] =
        "{\"source\":\"#include <stdio.h>\\nint main(void){FILE*f=fopen(\\\"../../.ssh/id_x\\\",\\\"r\\\");"
        "if(!f){perror(\\\"fopen\\\");return 1;}int c=fgetc(f);fclose(f);printf(\\\"got=%c\\\\n\\\",c);return 0;}\\n\"}";
    char leak_path[256];
    snprintf(leak_path, sizeof(leak_path), "%s/.ssh/leak.h", home);
    {
        FILE *lf = fopen(leak_path, "wb");
        CHECK(lf != nullptr);
        fputs("#define LEAK \"leaked_secret\"\n", lf);
        fclose(lf);
    }
    char script_include[1024];
    snprintf(script_include, sizeof(script_include),
             "{\"source\":\"#include \\\"%s\\\"\\n#include <stdio.h>\\n"
             "int main(void){puts(LEAK);return 0;}\\n\"}", leak_path);
    snprintf(proj, sizeof(proj), "%s/p/sub", home);
    env.cwd = proj;
    env.ask_unconfined = nullptr;

    CHECK(run_tool_sandboxed(&ts, script_read, &res) == FLY_OK);
    CHECK(res.is_error && strstr(res.content[0].as.text.text, "sandbox_allowed") != nullptr);
    fly_tool_result_free(&res);

    CHECK(run_tool_sandboxed(&ts, script_include, &res) == FLY_OK);
    CHECK(res.is_error && strstr(res.content[0].as.text.text, "sandbox_allowed") != nullptr);
    CHECK(strstr(res.content[0].as.text.text, "leaked_secret") == nullptr);
    fly_tool_result_free(&res);

    env.ask_unconfined = say_yes;
    env.tls_ctx_owner = &asked;
    asked = 0;
    CHECK(run_tool_sandboxed(&ts, script_read, &res) == FLY_OK);
    CHECK(asked == 1 && !res.is_error && strstr(res.content[0].as.text.text, "got=k") != nullptr);
    fly_tool_result_free(&res);

    asked = 0;
    CHECK(run_tool_sandboxed(&ts, script_include, &res) == FLY_OK);
    CHECK(asked == 1 && !res.is_error && strstr(res.content[0].as.text.text, "leaked_secret") != nullptr);
    fly_tool_result_free(&res);

    CHECK(setenv("HOME", old_home, 1) == 0);
    }
#endif

    fly_mutation_queue_destroy(mq);
    /* Cleanup temp dir. */
    char rm_cmd[256];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf %s", tmp);
    (void)system(rm_cmd);
}

/* Runs one filter on made-up output, padded past the size below which nothing is shortened. */
static char *compacted(const fly_toml_doc_t *cfg, const char *cmd, const char *raw) {
    fly_buf_t in, out;
    fly_buf_init(&in);
    fly_buf_init(&out);
    char name[48] = "";
    bool ok = fly_buf_append_cstr(&in, raw) == FLY_OK && fly_compact_output(cfg, cmd, in.data, in.len, &out, name);
    fly_buf_free(&in);
    if (!ok) { fly_buf_free(&out); return nullptr; }
    return out.data != nullptr ? fly_buf_detach(&out) : fly_heap_strdup("");
}

static void test_compact_output(void) {
    char pad[1200];
    memset(pad, 'p', sizeof(pad) - 1);
    pad[sizeof(pad) - 1] = '\0';
    char raw[4096];

    /* Line numbers stay right when context goes, and a removed line that looks like a header stays. */
    snprintf(raw, sizeof(raw), "diff --git a/x.c b/x.c\nindex 1..2 100644\n--- a/x.c\n+++ b/x.c\n@@ -10,12 +10,12 @@ int f(void)\n a\n b\n c\n--- old\n+new\n d\n e\n f\n g\n h\n i\n-z\n+y\n j\n"
                               "diff --git a/y.c b/y.c\n--- a/y.c\n+++ b/y.c\n@@ -1 +1 @@\n-%s\n+q\n\\ No newline at end of file\n", pad);
    char *t = compacted(nullptr, "cd /tmp && git diff HEAD", raw);
    CHECK(t != nullptr);
    if (t != nullptr) {
        CHECK(strstr(t, "@@ -12 +12 @@ int f(void)\n c\n--- old\n+new\n d\n@@ -19 +19 @@\n i\n-z\n+y\n j\n") != nullptr);
        CHECK(strstr(t, "index 1..2") == nullptr && strstr(t, "+++ b/x.c") == nullptr && strstr(t, " e\n") == nullptr);
        CHECK(strstr(t, "[+700 more bytes]\n+q\n\\ No newline") != nullptr);
    }
    free(t);
    CHECK(compacted(nullptr, "git diff -U10", raw) == nullptr);
    CHECK(compacted(nullptr, "git diff | cat", raw) == nullptr);
    CHECK(compacted(nullptr, "git diff && make", raw) == nullptr);

    snprintf(raw, sizeof(raw), "commit 0123456789012345678901234567890123456789 (HEAD -> main)\nAuthor: Ann B <a@b.c>\nDate:   Mon Dec 28 16:20:00 2026 -0500\n\n    Subject\n\n    one\n    two\n    three\n    %s\n", pad);
    t = compacted(nullptr, "git log -1", raw);
    CHECK(t != nullptr && strcmp(t, "0123456789 (HEAD -> main) Ann B, Dec 28 16:20:00 2026\n    Subject\n    one\n    two\n    [+2 more lines]\n") == 0);
    free(t);

    /* Errors stay, whatever the compiler was called with. */
    snprintf(raw, sizeof(raw), "clang -Werror -c a.c %s \\\n\t-o a.o\nmake[1]: Entering directory 'x'\na.c:1:2: error: bad\nclang: error: linker failed\n=== RUN T\n--- FAIL: T\nsame\nsame\nsame\nmake: *** [a] Error 1\n", pad);
    t = compacted(nullptr, "make -j8 2>&1", raw);
    CHECK(t != nullptr && strcmp(t, "a.c:1:2: error: bad\nclang: error: linker failed\n--- FAIL: T\nsame\n[the line above, 2 more times]\nmake: *** [a] Error 1\n"
                                    "[1 compiler commands hidden]\n[2 routine progress or passed-test lines hidden]\n") == 0);
    free(t);

    /* Your own filters win over the built-in ones; a broken pattern turns one off. */
    fly_toml_doc_t cfg;
    char err[128];
    static const char k_cfg[] = "[output_filters.tf]\nmatch = \"terraform plan\"\ndrop = [\"Refreshing state\", \"^p+$\"]\nmax_lines = 2\n[output_filters.bad]\nmatch = \"make\"\ndrop = [\"(\"]\n";
    CHECK(fly_toml_parse(&cfg, k_cfg, strlen(k_cfg), err, sizeof(err)) == FLY_OK);
    snprintf(raw, sizeof(raw), "a: Refreshing state...\n%s\none\ntwo\nPlan: 1 to add\n", pad);
    t = compacted(&cfg, "terraform plan -no-color", raw);
    CHECK(t != nullptr && strcmp(t, "two\nPlan: 1 to add\n[3 lines hidden by the filter \"tf\"]\n") == 0);
    free(t);
    CHECK(compacted(&cfg, "make", raw) == nullptr);
    fly_toml_destroy(&cfg);

    /* Through the bash tool: a shorter output only with the whole one saved, secrets masked, and readable. */
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    fly_tool_env_t env = { .cwd = "/tmp", .store = store };
    fly_agent_tool_t tb = fly_tool_bash_make(&env), tr = fly_tool_read_make(&env);
    fly_tool_result_t res = {};
    CHECK(run_tool_helper(&tb, "{\"command\":\"seq 1 3000; echo sk-abcdefghijklmnopqrstuvwxyz\"}", &res) == FLY_OK);
    const char *at = strstr(res.content[0].as.text.text, "read output:");
    CHECK(at != nullptr && strstr(res.content[0].as.text.text, "\n999\n") == nullptr);
    char args[96];
    snprintf(args, sizeof(args), "{\"path\":\"%.19s\",\"offset\":999,\"limit\":1}", at != nullptr ? at + 5 : "");
    fly_tool_result_free(&res);
    CHECK(run_tool_helper(&tr, args, &res) == FLY_OK);
    CHECK(!res.is_error && strncmp(res.content[0].as.text.text, "999\n", 4) == 0);
    fly_tool_result_free(&res);
    snprintf(strstr(args, "999"), 20, "3001,\"limit\":1}");
    CHECK(run_tool_helper(&tr, args, &res) == FLY_OK);
    CHECK(strncmp(res.content[0].as.text.text, "sk-****", 7) == 0);
    fly_tool_result_free(&res);
    CHECK(run_tool_helper(&tr, "{\"path\":\"output:000000000000\"}", &res) == FLY_OK);
    CHECK(res.is_error);
    fly_tool_result_free(&res);

    fly_output_saving_t sv[4];
    CHECK(fly_store_output_saving_add(store, "git diff", 100, 40) == FLY_OK && fly_store_output_saving_add(store, "git diff", 100, 60) == FLY_OK);
    CHECK(fly_store_output_savings(store, sv, 4) == 1 && sv[0].runs == 2 && sv[0].bytes_in == 200 && sv[0].bytes_out == 100);
    /* /short-output off: the same command then arrives whole; custom filter savings use custom:<name>. */
    fly_toml_doc_t seq = {};
    static const char seq_cfg[] = "[output_filters.seq]\nmatch = \"seq\"\nmax_lines = 5\n";
    CHECK(fly_toml_parse(&seq, seq_cfg, strlen(seq_cfg), nullptr, 0) == FLY_OK);
    env.config = &seq;
    for (int off = 0; off < 2; off++) {
        env.full_output = off;
        CHECK(run_tool_helper(&tb, "{\"command\":\"seq 1 500\"}", &res) == FLY_OK);
        CHECK((strstr(res.content[0].as.text.text, "\n77\n") != nullptr) == (off == 1));
        CHECK((strstr(res.content[0].as.text.text, "[Output shortened") == nullptr) == (off == 1));
        fly_tool_result_free(&res);
    }
    env.config = nullptr;
    fly_toml_destroy(&seq);
    size_t svn = fly_store_output_savings(store, sv, 4);
    bool saw_custom_seq = false;
    for (size_t i = 0; i < svn; i++) if (strcmp(sv[i].filter, "custom:seq") == 0) saw_custom_seq = true;
    CHECK(saw_custom_seq);
    CHECK(fly_store_output_savings_reset(store) == FLY_OK && fly_store_output_savings(store, sv, 4) == 0);
    /* Scoped outputs stay isolated per project cwd (identical content shared cleanly). */
    char sid_a[16], sid_b[16];
    char *sgot = nullptr;
    size_t slen = 0;
    CHECK(fly_store_output_put_cwd(store, "secret-proj-a", 13, "/proj-a", sid_a) == FLY_OK);
    CHECK(fly_store_output_get_cwd(store, sid_a, "/proj-a", &sgot, &slen) == FLY_OK && strcmp(sgot, "secret-proj-a") == 0);
    free(sgot);
    CHECK(fly_store_output_get_cwd(store, sid_a, "/proj-b", &sgot, &slen) == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_output_put_cwd(store, "secret-proj-a", 13, "/proj-b", sid_b) == FLY_OK && strcmp(sid_a, sid_b) == 0);
    CHECK(fly_store_output_get_cwd(store, sid_a, "/proj-a", &sgot, &slen) == FLY_OK);
    free(sgot);
    CHECK(fly_store_output_get_cwd(store, sid_a, "/proj-b", &sgot, &slen) == FLY_OK);
    free(sgot);
    /* Only the newest 300 are kept; pictures in the same table are left alone. */
    char id[16], first[16] = "", sha[65];
    CHECK(fly_store_blob_put(store, "image/png", "png", 3, sha) == FLY_OK);
    for (int i = 0; i < 301; i++) {
        char b[24];
        int n = snprintf(b, sizeof(b), "output %d", i);
        CHECK(fly_store_output_put(store, b, (size_t)n, id) == FLY_OK);
        if (i == 0) snprintf(first, sizeof(first), "%s", id);
    }
    char *got = nullptr;
    uint8_t *png = nullptr;
    size_t glen = 0;
    CHECK(fly_store_output_get(store, first, &got, &glen) == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_output_get(store, id, &got, &glen) == FLY_OK && strcmp(got, "output 300") == 0);
    CHECK(fly_store_blob_get(store, sha, nullptr, &png, &glen) == FLY_OK);
    free(got);
    free(png);
    fly_store_close(store);
}

static void test_input_history(void) {
    static const char *const hide[][2] = { /* line, the part that must not be stored */
        { "!curl -H 'Authorization: Bearer abc123def456' https://x.io", "abc123def456" },
        { "!curl -u bob:hunter2 https://x.io", "hunter2" },
        { "!export DB_PASSWORD=correcthorse && make", "correcthorse" },
        { "!mysql --password hunter --host db", "hunter" },
        { "!psql postgres://bob:s3cr3tpw@db/app", "s3cr3tpw" },
        { "!git clone https://0123456789abcdef0123@git.io/r", "0123456789abcdef0123" },
        { "post {\"api_key\": \"plain words here\"} to it", "plain words here" },
        { "!curl -d \"{\\\"password\\\":\\\"two words\\\"}\" x", "two words" },
        { "Password: opensesame", "opensesame" },
        { "the password is hunter2, try it", "hunter2" },
        { "use ghp_abcdefghij0123456789ABCD for it", "abcdefghij0123456789" },
        { "jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.c2lnbmF0dXJl", "c2lnbmF0dXJl" },
        { "try qX7vB2nLp9RtY4wKz8MdF3hJc6SgA5eU now", "qX7vB2nLp9" },
        { "-----BEGIN RSA PRIVATE KEY-----\nMIIabc\n-----END RSA PRIVATE KEY----- ok", "MIIabc" },
        { "-----BEGIN PRIVATE KEY-----\nMIIcut off", "MIIcut" },
        { "saved in fly: zebra-lamp-orbit", "zebra-lamp-orbit" },
        { "from the environment: violet-anchor", "violet-anchor" },
    };
    static const char *const keep[] = { /* stored unchanged */
        "!make test", "!git show 27092cd1f0e4b5a69788796a5b4c3d2e1f00112a", "!export TOKEN=$GITHUB_TOKEN",
        "fix the token: it expires too early", "why is the password field empty?", "max_tokens=4096",
        "if (token == null) return;", "ಕನ್ನಡ ಕ್ಷ", "the primary_key=id column", "see https://user@host.io/a?b=c",
        "explain src/modules/tools/guardrails.c and fly_store_history_add", "!echo \\", "npm_config_registry_override",
    };
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    CHECK(fly_store_auth_set(store, "p", "api_key", "zebra-lamp-orbit") == FLY_OK);
    (void)setenv("FLY_TEST_TOKEN", "violet-anchor", 1);

    fly_history_record_t *rows = nullptr;
    size_t n = 0;
    size_t nh = sizeof(hide) / sizeof(hide[0]), nk = sizeof(keep) / sizeof(keep[0]);
    for (size_t i = 0; i < nh; i++) CHECK(fly_store_history_add(store, 1, "s", "/r", "prompt", hide[i][0], nullptr) == FLY_OK);
    for (size_t i = 0; i < nk; i++) CHECK(fly_store_history_add(store, 1, "s", "/r", "prompt", keep[i], nullptr) == FLY_OK);
    CHECK(fly_store_history_list(store, 100, &rows, &n) == FLY_OK && n == nh + nk);
    for (size_t i = 0; i < nh && n == nh + nk; i++) {
        bool ok = strstr(rows[i].text, hide[i][1]) == nullptr && strstr(rows[i].text, "[redacted]") != nullptr;
        if (!ok) fprintf(stderr, "leaked: %s\n", rows[i].text);
        CHECK(ok);
        char *again = fly_store_redact(store, rows[i].text);
        if (again == nullptr || strcmp(again, rows[i].text) != 0) fprintf(stderr, "changed twice: %s\n", again ? again : "");
        CHECK(again != nullptr && strcmp(again, rows[i].text) == 0);
        free(again);
    }
    for (size_t i = 0; i < nk && n == nh + nk; i++) {
        if (strcmp(rows[nh + i].text, keep[i]) != 0) fprintf(stderr, "over-redacted: %s\n", rows[nh + i].text);
        CHECK(strcmp(rows[nh + i].text, keep[i]) == 0);
    }
    if (n > 2) CHECK(strcmp(rows[2].text, "!export DB_PASSWORD=[redacted] && make") == 0);
    fly_history_record_array_free(rows, n);

    /* Rewinding finds the prompt on screen even though the saved copy is filtered. */
    fly_session_record_t sess = {};
    CHECK(fly_store_session_create(store, "/r", "rw", nullptr, &sess) == FLY_OK);
    fly_entry_record_t e = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .ts_ms = 1 };
    snprintf(e.session_id, sizeof(e.session_id), "rw");
    e.text_body = fly_store_redact(store, "the password is hunter2");
    CHECK(fly_store_entry_append(store, &e) == FLY_OK);
    CHECK(fly_store_checkpoint_set(store, "rw", e.id, "/r", "tree1") == FLY_OK);
    char eid[64], ecwd[64], tree[64];
    CHECK(fly_store_checkpoint_find_by_text(store, "rw", "the password is hunter2", eid, ecwd, sizeof(ecwd), tree) == FLY_OK && strcmp(tree, "tree1") == 0);
    CHECK(fly_store_checkpoint_find_by_text(store, "rw", e.text_body, eid, ecwd, sizeof(ecwd), tree) == FLY_OK);
    CHECK(fly_store_checkpoint_find_by_text(store, "rw", "something else", eid, ecwd, sizeof(ecwd), tree) == FLY_ERR_NOT_FOUND);
    fly_entry_record_free(&e);

    CHECK(fly_store_history_clear(store) == FLY_OK);
    int64_t id = 0;
    CHECK(fly_store_history_add(store, 1, "s", "/a", "shell", "!ls", nullptr) == FLY_OK);
    CHECK(fly_store_history_add(store, 2, nullptr, "/a", "shell", "!pwd", nullptr) == FLY_OK);
    CHECK(fly_store_history_add(store, 3, "s", "/b", "shell", "!ls", &id) == FLY_OK && id > 0);
    CHECK(fly_store_history_finish(store, id, true, 12) == FLY_OK);
    CHECK(fly_store_history_list(store, 100, &rows, &n) == FLY_OK && n == 2);
    if (n == 2) CHECK(strcmp(rows[0].text, "!pwd") == 0 && rows[1].uses == 2 && strcmp(rows[1].cwd, "/b") == 0);
    fly_history_record_array_free(rows, n);
    fly_store_close(store);
}

static void check_allow(const char *cwd, const char *cmd, const fly_allow_rule_t *r, size_t n, fly_allow_t want) {
    char why[128] = "";
    fly_allow_t got = fly_allow_check(cmd, cwd, r, n, why, sizeof(why));
    if (got != want) fprintf(stderr, "allow(%s) = %d, wanted %d\n", cmd, (int)got, (int)want);
    CHECK(got == want);
}

static void test_allow(void) {
    char root[64], dir[1024], cmd[400];
    snprintf(root, sizeof(root), "/tmp/fly_m3_allow_%ld", (long)getpid());
    snprintf(cmd, sizeof(cmd), "mkdir -p %s/.git %s/sub %s/evil/objects %s/other/.git %s/.fly-worktrees/2/sub && touch %s/evil/HEAD", root, root, root, root, root, root);
    CHECK(system(cmd) == 0 && fly_allow_dir(root, dir));

    static const char *const reads[] = {
        "ls -la", "git status", "git log --oneline -5 | head -3", "rg -n 'a|b; rm' src/*.c 2>/dev/null", "cat a.c; wc -l b.c",
        "grep \"foo\\|bar\" x 2>&1 | sort | uniq -c", "sed -n '10,20p' a.c", "find . -name '*.c'", "ls\n\npwd\n", "git branch -a",
        "cd sub && ls", "echo hi > /dev/null", "git diff -- a.c || true",
    };
    static const char *const asks[] = {
        "", "rm -rf x", "ls; rm x", "ls && rm x", "ls | sh", "ls & rm x", "ls\nrm x", "echo $(rm x)", "echo `rm x`", "echo \"$(rm x)\"", "ls $X",
        "echo hi > f", "echo hi >> f", "echo hi>f", "cat < f", "ls 2>f", "ls >&3", "(ls)", "{ ls; }", "ls {a,b}", "ls # x", "ls 'x", "ls \"x", "ls \\",
        "ls &&", "&& ls", "ls | | wc", "ls |& sh", "A=b ls", "PATH=. ls", "./ls", "sudo ls", "command ls", "if ls; then rm x; fi",
        "find . -delete", "find . -exec rm {} +", "find . -execdir x", "find . -fprintf f x", "find . \\-delete", "find . '-ex''ec' rm",
        "rg --pre ./x a", "rg * a", "rg foo -*", "rg foo \"\"*", "sort -o f a", "sort -uof a", "sort --output=f a", "sort --compress-program=./x a",
        "uniq a b", "sed -n 'w f' a", "sed -i s/a/b/ f", "sed -n 1p -i f", "sed -n '1p;w f' a", "file -C -m x", "ls > /dev/nullx", "ls >/dev/null/../x",
        "git push", "git -c core.pager=x log", "git diff --output=f", "git log --outp f", "git diff --ext-diff", "git branch -D x", "git branch new",
        "git", "git grep -Ox a", "cd evil && git status", "cd other && git status", "cd .. && ls", "cd sub | ls", "cd nowhere && ls", "cd && ls", "cd -", "ls \r rm",
    };
    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) check_allow(root, reads[i], nullptr, 0, FLY_ALLOW_READ_ONLY);
    for (size_t i = 0; i < sizeof(asks) / sizeof(asks[0]); i++) check_allow(root, asks[i], nullptr, 0, FLY_ALLOW_ASK);
    char sub[128];
    snprintf(sub, sizeof(sub), "%s/evil", root);
    check_allow(sub, "git status", nullptr, 0, FLY_ALLOW_ASK);

    fly_allow_rule_t r[2] = {
        { .kind = (char *)"prefix", .text = (char *)"make test", .dir = dir },
        { .kind = (char *)"exact", .text = (char *)"FOO=1 ./go > out", .dir = dir },
    };
    static const struct { const char *cmd; fly_allow_t want; } by_rule[] = {
        { "make test", FLY_ALLOW_RULE }, { "make test V=1 2>&1 | tail -5", FLY_ALLOW_RULE }, { "git status && make test", FLY_ALLOW_RULE },
        { "FOO=1 ./go > out", FLY_ALLOW_RULE }, { "make", FLY_ALLOW_ASK }, { "make tests", FLY_ALLOW_ASK }, { "make  'test'", FLY_ALLOW_RULE },
        { "rm -rf x; make test", FLY_ALLOW_ASK }, { "make test; rm -rf x", FLY_ALLOW_ASK }, { "make test > f", FLY_ALLOW_ASK },
        { "cat x | make test", FLY_ALLOW_ASK }, { "cd sub && make test", FLY_ALLOW_ASK }, { "PATH=. make test", FLY_ALLOW_ASK },
        { "FOO=1 ./go > out2", FLY_ALLOW_ASK }, { "make test $(rm x)", FLY_ALLOW_ASK }, { "echo make test; ls -R", FLY_ALLOW_READ_ONLY },
    };
    for (size_t i = 0; i < sizeof(by_rule) / sizeof(by_rule[0]); i++) check_allow(root, by_rule[i].cmd, r, 2, by_rule[i].want);
    snprintf(cmd, sizeof(cmd), "cd %s && make test", root);
    check_allow(root, cmd, r, 2, FLY_ALLOW_RULE);
    check_allow("/tmp", cmd, r, 2, FLY_ALLOW_RULE);
    check_allow("/tmp", "make test", r, 2, FLY_ALLOW_ASK);
    snprintf(sub, sizeof(sub), "%s/.fly-worktrees/2", root);
    check_allow(sub, "make test", r, 2, FLY_ALLOW_RULE); /* a pane's isolated copy is the same project */
    check_allow(sub, "cd sub && make test", r, 2, FLY_ALLOW_ASK);

    static const char *const offers[][2] = {
        { "make test", "make test" }, { "git status && npm run build --x 2>&1 | tail", "npm run build" }, { "cargo test -q", "cargo test" },
        { "git commit -m 'x y'", "git commit" }, { "make", "" }, { "npm run", "" }, { "npm install x", "" }, { "git push origin", "" },
        { "python3 a.py", "" }, { "/usr/bin/python3 a.py", "" }, { "sudo make test", "" }, { "rm x", "" }, { "make -C x test", "" }, { "make a && make b", "" },
        { "cat x | make test", "" }, { "make test > f", "" }, { "ls", "" }, { "A=1 make", "" }, { "bash x.sh", "" },
    };
    for (size_t i = 0; i < sizeof(offers) / sizeof(offers[0]); i++) {
        char p[96], d[1024] = "";
        bool ok = fly_allow_offer(offers[i][0], root, p, sizeof(p), d);
        if (strcmp(p, offers[i][1]) != 0) fprintf(stderr, "offer(%s) = '%s'\n", offers[i][0], p);
        CHECK(ok == (offers[i][1][0] != '\0') && strcmp(p, offers[i][1]) == 0);
        if (!ok) continue;
        fly_allow_rule_t made = { .kind = (char *)"prefix", .text = p, .dir = d };
        check_allow(root, offers[i][0], &made, 1, FLY_ALLOW_RULE); /* accepting an offer must be enough next time */
    }

    fly_store_t *store = nullptr;
    fly_allow_rule_t *rows = nullptr;
    size_t n = 0;
    fly_session_record_t sess = {};
    CHECK(fly_store_open(":memory:", &store) == FLY_OK && fly_store_session_create(store, dir, "s1", nullptr, &sess) == FLY_OK);
    CHECK(fly_store_allow_add(store, "prefix", "make test", dir, "") == FLY_OK && fly_store_allow_add(store, "prefix", "make test", dir, "") == FLY_OK);
    CHECK(fly_store_allow_add(store, "exact", "./x", dir, "s1") == FLY_OK);
    CHECK(fly_store_allow_add(store, "exact", "curl -u bob:hunter2 https://x.io", dir, "") != FLY_OK);
    CHECK(fly_store_allow_list(store, "s2", &rows, &n) == FLY_OK && n == 1);
    fly_allow_rule_array_free(rows, n);
    CHECK(fly_store_allow_list(store, "s1", &rows, &n) == FLY_OK && n == 2);
    fly_allow_rule_array_free(rows, n);
    CHECK(fly_store_session_delete(store, "s1") == FLY_OK && fly_store_allow_list(store, nullptr, &rows, &n) == FLY_OK && n == 1);
    int64_t id = n == 1 ? rows[0].id : -1;
    fly_allow_rule_array_free(rows, n);
    CHECK(fly_store_allow_remove(store, id) == FLY_OK && fly_store_allow_remove(store, id) == FLY_ERR_NOT_FOUND);
    char *tbody = nullptr;
    CHECK(fly_store_template_add(store, "review", "Review this diff:\n- bugs\n- tests") == FLY_OK);
    CHECK(fly_store_template_add(store, "review", "Review it again") == FLY_OK); /* same name replaces */
    CHECK(fly_store_template_add(store, "bad name", "x") != FLY_OK && fly_store_template_add(store, "leak", "curl -u bob:hunter2 https://x.io") != FLY_OK);
    CHECK(fly_store_template_get(store, "review", &tbody) == FLY_OK && tbody != nullptr && strcmp(tbody, "Review it again") == 0);
    free(tbody);
    tbody = nullptr;
    fly_template_record_t *trows = nullptr;
    size_t tn = 0;
    CHECK(fly_store_template_list(store, &trows, &tn) == FLY_OK && tn == 1 && strcmp(trows[0].name, "review") == 0);
    fly_template_array_free(trows, tn);
    CHECK(fly_store_template_get(store, "leak", &tbody) == FLY_ERR_NOT_FOUND && tbody == nullptr);
    CHECK(fly_store_template_del(store, "review") == FLY_OK && fly_store_template_del(store, "review") == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_backup_db(store, "/tmp/fly_m3_backup_test.db") == FLY_OK);
    (void)remove("/tmp/fly_m3_backup_test.db");
    fly_store_close(store);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
}

static void run_shell(fly_store_t *store, const char *cwd, const char *cmd, bool ok) {
    int64_t id = 0;
    CHECK(fly_store_history_add(store, fly_now_ms(), "s", cwd, "shell", cmd, &id) == FLY_OK && id > 0);
    CHECK(fly_store_history_finish(store, id, ok, 1) == FLY_OK);
}

static void check_suggest(fly_store_t *store, const char *cwd, const char *typed, const char *want, bool want_fix) {
    bool fix = false;
    char *got = fly_store_history_suggest(store, cwd, typed, &fix);
    bool ok = want == nullptr ? got == nullptr : got != nullptr && strcmp(got, want) == 0 && fix == want_fix;
    if (!ok) fprintf(stderr, "suggest(%s, '%s') = %s, wanted %s\n", cwd, typed, got ? got : "nothing", want ? want : "nothing");
    CHECK(ok);
    free(got);
}

static void test_history_suggest(void) {
    CHECK(fly_typo_distance("git", 3, "gti", 3) == 1 && fly_typo_distance("make", 4, "MAKE", 4) == 0);
    CHECK(fly_typo_distance("docker", 6, "doker", 5) == 1 && fly_typo_distance("ls", 2, "grep", 4) == 3);

    char dir[40], db[64], file[64];
    snprintf(dir, sizeof(dir), "/tmp/fly_m3_hist_%ld", (long)getpid());
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(db, sizeof(db), "%s/t.db", dir);
    snprintf(file, sizeof(file), "%s/zsh_history", dir);
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(db, &store) == FLY_OK);
    if (store == nullptr) return;

    /* zsh: times, a command over two lines, an escaped byte (U+0C83 ends in 0x83), a secret. */
    FILE *fp = fopen(file, "wb");
    CHECK(fp != nullptr);
    if (fp == nullptr) return;
    fputs(": 1700000000:0;git status\n: 1700000001:2;for f in *; do\\\necho $f; done\n: 1700000002:0;echo \xe0\xb2\x83\xa3\n"
          ": 1700000003:0;export DB_PASSWORD=correcthorse\nplain old line\n", fp);
    fclose(fp);
    size_t got = 0, n = 0;
    fly_history_record_t *rows = nullptr;
    run_shell(store, "/a", "!typed here", true);
    CHECK(fly_store_history_import(store, file, &got) == FLY_OK && got == 5);
    CHECK(fly_store_history_import(store, file, &got) == FLY_OK && got == 5); /* replaces, does not add */
    CHECK(fly_store_history_list(store, 100, &rows, &n) == FLY_OK && n == 6);
    if (n == 6) {
        CHECK(strcmp(rows[0].text, "!git status") == 0 && rows[0].ts_ms == 1700000000000u && rows[0].ok == -1 && rows[0].uses == 1);
        CHECK(strcmp(rows[1].text, "!for f in *; do\necho $f; done") == 0);
        CHECK(strcmp(rows[2].text, "!echo \xe0\xb2\x83") == 0);
        CHECK(strstr(rows[3].text, "correcthorse") == nullptr && strstr(rows[3].text, "[redacted]") != nullptr);
        CHECK(strcmp(rows[4].text, "!plain old line") == 0);
        CHECK(strcmp(rows[5].text, "!typed here") == 0 && rows[5].ok == 1);
    }
    fly_history_record_array_free(rows, n);
    CHECK(fly_store_history_import(store, "/nonexistent", &got) == FLY_ERR_NOT_FOUND);
    check_suggest(store, "/a", "exp", nullptr, false); /* never offers a line with a hole in it */
    check_suggest(store, "/a", "for", nullptr, false);

    /* bash: the time is on the line before. An import into empty history must not take ids that mean "not saved". */
    CHECK(fly_store_history_clear(store) == FLY_OK);
    snprintf(file, sizeof(file), "%s/bash_history", dir);
    fp = fopen(file, "wb");
    CHECK(fp != nullptr);
    if (fp == nullptr) return;
    fputs("#1700000000\nls -la\n# a comment\n", fp);
    fclose(fp);
    CHECK(fly_store_history_import(store, file, &got) == FLY_OK && got == 2);
    run_shell(store, "/a", "!first", true);
    CHECK(fly_store_history_clear(store) == FLY_OK);

    /* This folder first, then what usually follows, then a fix after a failure. */
    run_shell(store, "/a", "!git push", true);
    run_shell(store, "/b", "!git pull", true);
    run_shell(store, "/b", "!git pull", true);
    check_suggest(store, "/a", "git p", "git push", false);
    check_suggest(store, "/b", "git p", "git pull", false);
    check_suggest(store, "/b", "git pull", nullptr, false);
    check_suggest(store, "/b", "100%", nullptr, false);
    run_shell(store, "/a", "!make", true);
    run_shell(store, "/a", "!./run", true);
    run_shell(store, "/a", "!make", true);
    check_suggest(store, "/a", "", "./run", false);
    run_shell(store, "/a", "!git psuh", false);
    check_suggest(store, "/a", "", "git push", true);
    run_shell(store, "/a", "!gti log -3", false);
    check_suggest(store, "/a", "", "git log -3", true);
    run_shell(store, "/a", "!npm test", false);
    run_shell(store, "/a", "!npm run test:unit", true);
    run_shell(store, "/a", "!npm test", false);
    check_suggest(store, "/a", "", "npm run test:unit", true);
    run_shell(store, "/a", "!git pull", false); /* known to work, so not a typo of git push */
    check_suggest(store, "/a", "", "git pull", false);

    fly_history_replay_t rp = {};
    CHECK(fly_store_history_replay(store, 100, &rp) == FLY_OK && rp.commands == 12 && rp.next_shown >= rp.next_right && rp.typed_right > 0);

    /* Indic words are found whole. */
    fly_store_close(store);
    char sh[400];
    snprintf(sh, sizeof(sh), "rm -rf '%s'", dir);
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    fly_session_record_t sess = {};
    CHECK(fly_store_session_create(store, "/r", "kn", nullptr, &sess) == FLY_OK);
    fly_entry_record_t e = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .ts_ms = 1, .text_body = fly_heap_strdup("ಲಾಗಿನ್ ಪರೀಕ್ಷೆ") };
    snprintf(e.session_id, sizeof(e.session_id), "kn");
    CHECK(fly_store_entry_append(store, &e) == FLY_OK);
    fly_entry_record_free(&e);
    fly_fts_hit_t *hits = nullptr;
    CHECK(fly_store_search_fts(store, "ಲಾಗಿ*", 5, &hits, &n) == FLY_OK && n == 1);
    free(hits);
    CHECK(fly_store_search_fts(store, "ಗ", 5, &hits, &n) == FLY_OK && n == 0);
    free(hits);
    fly_store_close(store);
    (void)system(sh);
}

static void test_workspaces(void) {
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    fly_workspace_record_t ws = {}, ws2 = {}, got = {};
    CHECK(fly_store_workspace_create(store, nullptr, "/tmp/my-proj", &ws) == FLY_OK);
    CHECK(strcmp(ws.name, "my-proj") == 0 && strcmp(ws.root_path, "/tmp/my-proj") == 0);
    CHECK(fly_store_workspace_create(store, "dup", "/tmp/my-proj", &ws2) == FLY_ERR_ALREADY_EXISTS);
    snprintf(ws.model_provider, sizeof(ws.model_provider), "anthropic");
    snprintf(ws.model_id, sizeof(ws.model_id), "claude-opus-4-6");
    snprintf(ws.thinking_level, sizeof(ws.thinking_level), "high");
    snprintf(ws.tool_mode, sizeof(ws.tool_mode), "ask");
    snprintf(ws.verify_cmd, sizeof(ws.verify_cmd), "make test");
    snprintf(ws.notes, sizeof(ws.notes), "C23 codebase");
    CHECK(fly_store_workspace_update(store, &ws) == FLY_OK);
    CHECK(fly_store_workspace_find(store, "MY-PROJ", &got) == FLY_OK && strcmp(got.id, ws.id) == 0 &&
          strcmp(got.model_id, "claude-opus-4-6") == 0 && strcmp(got.tool_mode, "ask") == 0 &&
          strcmp(got.verify_cmd, "make test") == 0 && strcmp(got.notes, "C23 codebase") == 0);
    CHECK(fly_store_workspace_get_by_path(store, "/tmp/my-proj", &got) == FLY_OK && strcmp(got.id, ws.id) == 0);

    fly_workspace_record_t *list = nullptr;
    size_t n = 0;
    CHECK(fly_store_workspace_list(store, &list, &n) == FLY_OK && n == 1 && strcmp(list[0].id, ws.id) == 0);
    free(list);

    /* Attach, lookup latest, detach, re-attach, and verify ON DELETE SET NULL. */
    fly_session_record_t s1 = {}, s2 = {}, out = {};
    CHECK(fly_store_session_create(store, "/tmp/my-proj", "ws-s1", nullptr, &s1) == FLY_OK);
    CHECK(fly_store_session_set_workspace(store, s1.id, ws.id) == FLY_OK);
    CHECK(fly_store_session_get(store, s1.id, &out) == FLY_OK && strcmp(out.workspace_id, ws.id) == 0);
    CHECK(fly_store_session_latest_for_workspace(store, ws.id, &out) == FLY_OK && strcmp(out.id, s1.id) == 0);
    CHECK(fly_store_session_set_workspace(store, s1.id, nullptr) == FLY_OK);
    CHECK(fly_store_session_get(store, s1.id, &out) == FLY_OK && out.workspace_id[0] == '\0');
    CHECK(fly_store_session_set_workspace(store, s1.id, ws.id) == FLY_OK);
    CHECK(fly_store_session_create(store, "/tmp/my-proj", "ws-s2", nullptr, &s2) == FLY_OK);
    CHECK(fly_store_session_set_workspace(store, s2.id, ws.id) == FLY_OK);
    CHECK(fly_store_workspace_delete(store, ws.id) == FLY_OK);
    CHECK(fly_store_workspace_delete(store, ws.id) == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_session_get(store, s1.id, &out) == FLY_OK && out.workspace_id[0] == '\0');
    CHECK(fly_store_session_get(store, s2.id, &out) == FLY_OK && out.workspace_id[0] == '\0');

    /* Workspace-scoped memory stays isolated from another scope and global. */
    CHECK(fly_store_memory_set(store, "ws:abc", "build", "make") == FLY_OK);
    fly_memory_record_t *mems = nullptr;
    size_t mcnt = 0;
    CHECK(fly_store_memory_list(store, "ws:abc", 10, &mems, &mcnt) == FLY_OK && mcnt == 1);
    fly_memory_record_array_free(mems, mcnt);
    CHECK(fly_store_memory_list(store, "ws:other", 10, &mems, &mcnt) == FLY_OK && mcnt == 0);
    fly_memory_record_array_free(mems, mcnt);
    fly_store_close(store);
}

static void redact_cb(char *buf, size_t len) {
    (void)fly_guardrails_redact_secrets(buf, len);
}

typedef struct trace_worker_arg {
    const char *sid;
    const char *tag;
    bool        ok;
} trace_worker_arg_t;

static void *trace_worker_fn(void *arg) {
    trace_worker_arg_t *w = (trace_worker_arg_t *)arg;
    (void)fly_trace_turn_begin(w->sid, "m-tls", w->tag);
    for (int i = 0; i < 6; i++) {
        fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, w->tag, "step %d", i);
    }
    fly_trace_turn_t snap = {};
    w->ok = fly_trace_turn_end_snapshot(&snap) && strcmp(snap.session_id, w->sid) == 0 && snap.span_count == 6u;
    for (size_t i = 0; w->ok && i < snap.span_count; i++) {
        if (strcmp(snap.spans[i].title, w->tag) != 0) w->ok = false;
    }
    fly_trace_turn_free(&snap);
    return nullptr;
}

static void test_trace(void) {
    fly_trace_clear();
    fly_trace_set_redactor(redact_cb);
    fly_trace_set_capture_wire(false);
    (void)fly_trace_turn_begin("s1", "claude-opus-4-6", "hello sk-abcdefghijklmnopqrstuvwxyz");
    fly_trace_turn_set_meta("anthropic", "ask", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    fly_trace_turn_set_entry("e1");
    fly_trace_turn_mark_ttft();
    fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "guardrails", "ok");
    static const char wire[] = "{\"prompt\":\"sk-abcdefghijklmnopqrstuvwxyz\"}";
    fly_trace_span_t ws = { .cat = FLY_TRACE_CAT_WIRE, .status = FLY_TRACE_OK, .bytes_out = sizeof(wire) - 1u };
    snprintf(ws.title, sizeof(ws.title), "anthropic");
    fly_trace_span_add(&ws, wire, sizeof(wire) - 1u);
    fly_trace_turn_set_status("ok", 0.0125);
    fly_trace_turn_end();

    fly_trace_turn_t tr = {};
    CHECK(fly_trace_turn_count() == 1 && fly_trace_snapshot_turn(0, &tr));
    CHECK(!tr.active && tr.span_count == 2 && tr.dropped_spans == 0);
    CHECK(strstr(tr.prompt, "sk-abcd") == nullptr && !tr.wire_captured && tr.spans[1].payload == nullptr);
    CHECK(strlen(tr.spans[1].wire_sha256) == 64u); /* hashed even in meta-only mode */
    CHECK(strcmp(tr.provider, "anthropic") == 0 && strcmp(tr.tool_mode, "ask") == 0 && strcmp(tr.entry_id, "e1") == 0);
    fly_trace_turn_free(&tr);

    /* Opt-in full wire mode captures and redacts payload. */
    fly_trace_set_capture_wire(true);
    (void)fly_trace_turn_begin("s2", "gpt-4o", "ping");
    fly_trace_span_add(&ws, wire, sizeof(wire) - 1u);
    fly_trace_turn_t full_snap = {};
    CHECK(fly_trace_turn_end_snapshot(&full_snap) && full_snap.wire_captured && full_snap.spans[0].payload != nullptr);
    CHECK(strstr(full_snap.spans[0].payload, "sk-abcd") == nullptr);

    /* Dropped-span counter increments past FLY_TRACE_SPAN_CAP instead of silently losing count. */
    (void)fly_trace_turn_begin("s-drop", "gpt-4o", "many");
    for (size_t i = 0; i < FLY_TRACE_SPAN_CAP + 5u; i++) {
        fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "s", "x");
    }
    fly_trace_turn_t drop_snap = {};
    CHECK(fly_trace_turn_end_snapshot(&drop_snap) && drop_snap.span_count == FLY_TRACE_SPAN_CAP && drop_snap.dropped_spans == 5u);
    fly_trace_turn_free(&drop_snap);

    /* Per-thread active turn isolation under concurrent workers. */
    trace_worker_arg_t a = { .sid = "ta", .tag = "alpha" }, b = { .sid = "tb", .tag = "beta" };
    pthread_t th1, th2;
    CHECK(pthread_create(&th1, nullptr, trace_worker_fn, &a) == 0);
    CHECK(pthread_create(&th2, nullptr, trace_worker_fn, &b) == 0);
    pthread_join(th1, nullptr);
    pthread_join(th2, nullptr);
    CHECK(a.ok && b.ok);

    /* SQLite persistence: save, list, load (with redacted blob), dedup, JSONL export, 30-day prune. */
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    int64_t tid1 = 0, tid2 = 0, tid_old = 0;
    CHECK(fly_store_trace_save(store, &full_snap, &tid1) == FLY_OK && tid1 > 0);
    CHECK(fly_store_trace_save(store, &full_snap, &tid2) == FLY_OK && tid2 > tid1);
    fly_trace_turn_t old_t = full_snap;
    old_t.started_ms = fly_now_ms() - 40ull * 86400ull * 1000ull;
    CHECK(fly_store_trace_save(store, &old_t, &tid_old) == FLY_OK && tid_old > 0);
    fly_trace_turn_free(&full_snap);

    size_t cnt = 0;
    CHECK(fly_store_trace_count(store, "s2", &cnt) == FLY_OK && cnt == 3u);
    fly_trace_turn_record_t *recs = nullptr;
    size_t rcnt = 0;
    CHECK(fly_store_trace_list(store, "s2", 10u, &recs, &rcnt) == FLY_OK && rcnt == 3u);
    free(recs);

    fly_trace_turn_t loaded = {};
    CHECK(fly_store_trace_load(store, tid1, &loaded) == FLY_OK);
    CHECK(loaded.db_id == tid1 && loaded.span_count == 1u && loaded.spans[0].payload != nullptr);
    CHECK(strstr(loaded.spans[0].payload, "sk-abcd") == nullptr);
    CHECK(strlen(loaded.spans[0].blob_sha256) == 64u && strlen(loaded.spans[0].wire_sha256) == 64u);
    fly_trace_turn_free(&loaded);

    fly_buf_t jsonl;
    fly_buf_init(&jsonl);
    CHECK(fly_store_trace_export_jsonl(store, "s2", 10u, &jsonl) == FLY_OK && jsonl.data != nullptr);
    CHECK(strstr(jsonl.data, "\"type\":\"trace_turn\"") != nullptr && strstr(jsonl.data, "\"events\":[") != nullptr);
    fly_buf_free(&jsonl);

    size_t deleted = 0;
    CHECK(fly_store_trace_prune(store, 30u, &deleted) == FLY_OK && deleted == 1u);
    CHECK(fly_store_trace_count(store, "s2", &cnt) == FLY_OK && cnt == 2u);
    fly_store_close(store);

    /* Ring caps at FLY_TRACE_TURN_CAP. */
    for (size_t i = 0; i < FLY_TRACE_TURN_CAP + 3u; i++) {
        (void)fly_trace_turn_begin("ring", "m", "x");
        fly_trace_turn_end();
    }
    CHECK(fly_trace_turn_count() == FLY_TRACE_TURN_CAP);
    fly_trace_set_capture_wire(false);
    fly_trace_clear();
    CHECK(fly_trace_turn_count() == 0);
}

static void test_empty_sessions(void) {
    fly_store_t *store = nullptr;
    CHECK(fly_store_open(":memory:", &store) == FLY_OK);
    fly_session_record_t s = {}, got = {};
    CHECK(fly_store_session_create(store, "/tmp", "empty-1", nullptr, &s) == FLY_OK);
    CHECK(fly_store_session_create(store, "/tmp", "named-1", nullptr, &s) == FLY_OK);
    CHECK(fly_store_session_set_name(store, "named-1", "Keep me") == FLY_OK);
    CHECK(fly_store_session_create(store, "/tmp", "parent-1", nullptr, &s) == FLY_OK);
    CHECK(fly_store_session_create(store, "/tmp", "child-1", "parent-1", &s) == FLY_OK);
    CHECK(fly_store_session_create(store, "/tmp", "used-1", nullptr, &s) == FLY_OK);
    fly_entry_record_t e = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .ts_ms = 1, .text_body = strdup("hi") };
    snprintf(e.session_id, sizeof(e.session_id), "used-1");
    CHECK(fly_store_entry_append(store, &e) == FLY_OK);
    fly_entry_record_free(&e);

    CHECK(fly_store_session_delete_if_empty(store, "empty-1") == FLY_OK);
    CHECK(fly_store_session_delete_if_empty(store, "named-1") == FLY_OK);
    CHECK(fly_store_session_delete_if_empty(store, "parent-1") == FLY_OK);
    CHECK(fly_store_session_delete_if_empty(store, "used-1") == FLY_OK);
    CHECK(fly_store_session_get(store, "empty-1", &got) == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_session_get(store, "named-1", &got) == FLY_OK);
    CHECK(fly_store_session_get(store, "parent-1", &got) == FLY_OK);
    CHECK(fly_store_session_get(store, "used-1", &got) == FLY_OK);

    CHECK(fly_store_session_create(store, "/tmp", "keep-empty", nullptr, &s) == FLY_OK);
    CHECK(fly_store_session_prune_empty(store, "keep-empty", 0) == FLY_OK);
    CHECK(fly_store_session_get(store, "keep-empty", &got) == FLY_OK);
    CHECK(fly_store_session_get(store, "child-1", &got) == FLY_ERR_NOT_FOUND);
    CHECK(fly_store_session_get(store, "parent-1", &got) == FLY_OK); /* still kept by itself? no, child gone now */
    CHECK(fly_store_session_prune_empty(store, "keep-empty", 0) == FLY_OK);
    CHECK(fly_store_session_get(store, "parent-1", &got) == FLY_ERR_NOT_FOUND);
    fly_store_close(store);
}

int main(void) {
    test_allow();
    test_history_suggest();
    test_toml();
    test_sqlite_store_tree_compaction_fts_blobs();
    test_input_history();
    test_truncation_prompt_and_compaction();
    test_builtin_tools();
    test_compact_output();
    test_workspaces();
    test_trace();
    test_empty_sessions();

    if (g_failures > 0) {
        fprintf(stderr, "[M3] FAILED (%d failures)\n", g_failures);
        return 1;
    }
    puts("[M3] ALL TESTS PASSED");
    return 0;
}
