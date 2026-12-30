#include "fly/guardrails.h"
#include "fly/json.h"
#include "fly/module.h"
#include "fly/store.h"
#include "fly/tools.h"
#include "tool_common.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

extern char **environ;

/* One private scratch directory per call: tool calls run in parallel worker threads of one
 * process, so a PID-based file name would let concurrent scripts overwrite each other. */
static bool make_tmpdir(char dir[PATH_MAX]) {
    const char *base = getenv("TMPDIR");
    if (base == nullptr || base[0] == '\0') base = "/tmp";
    size_t bl = strlen(base);
    while (bl > 1 && base[bl - 1] == '/') bl--;
    int n = snprintf(dir, PATH_MAX, "%.*s/fly_script_XXXXXX", (int)bl, base);
    return n > 0 && n < PATH_MAX && mkdtemp(dir) != nullptr;
}

static void cleanup_tmp(const char *dir, const char *src_tmp, const char *bin) {
    if (src_tmp != nullptr && src_tmp[0] != '\0') (void)remove(src_tmp);
    if (bin != nullptr && bin[0] != '\0') (void)remove(bin);
    if (dir != nullptr && dir[0] != '\0') (void)rmdir(dir);
}

/* Same explanation bash adds when the macOS sandbox stopped a command. */
static void append_sandbox_hint(fly_buf_t *buf) {
    (void)fly_buf_append_cstr(buf,
        "\n\nfly's sandbox limited this script: it can only write to the project, temp folders and package caches, and "
        "cannot read saved keys. If it needs more, tell the user. The settings are sandbox_allowed and sandbox_auto in "
        "~/.fly/config.toml.");
}

/* Cap output like bash does and save the full text as output:<id> so the model can read it. */
static void cap_output_text(const fly_tool_env_t *env, const char *text, size_t len, fly_buf_t *out) {
    fly_trunc_result_t tr = {};
    if (fly_truncate_tail(text != nullptr ? text : "", text != nullptr ? len : 0u,
                          FLY_DEFAULT_MAX_LINES, FLY_DEFAULT_MAX_BYTES, &tr) != FLY_OK) {
        if (text != nullptr && len > 0) (void)fly_buf_append(out, text, len);
        return;
    }
    if (tr.content != nullptr) (void)fly_buf_append(out, tr.content, strlen(tr.content));
    if (tr.truncated) {
        char id[16] = "";
        if (env != nullptr && env->store != nullptr) {
            fly_buf_t full;
            fly_buf_init(&full);
            (void)fly_buf_append(&full, text, len);
            if (env->config == nullptr || fly_toml_get_bool(env->config, "guardrails.redact_secrets", true)) {
                (void)fly_guardrails_redact_secrets(full.data, full.len);
            }
            if (fly_store_output_put_cwd(env->store, full.data != nullptr ? full.data : "", full.len, env->cwd, id) != FLY_OK) {
                id[0] = '\0';
            }
            fly_buf_free(&full);
        }
        (void)fly_buf_append_fmt(out, "\n\n[Output truncated: showing last %zu of %zu lines.%s%s]",
                                 tr.output_lines, tr.total_lines,
                                 id[0] ? " For all of it, read output:" : "", id[0] ? id : "");
    }
    fly_trunc_result_free(&tr);
}

static char *read_all(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr) return nullptr;
    fly_buf_t b;
    fly_buf_init(&b);
    char tmp[4096];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
        if (fly_buf_append(&b, tmp, n) != FLY_OK) {
            fclose(fp);
            fly_buf_free(&b);
            return nullptr;
        }
    }
    fclose(fp);
    if (out_len) *out_len = b.len;
    return fly_buf_detach(&b);
}

static bool needs_script_lib(const char *src, size_t n) {
    static const char *const k[] = {
        "fly/script.h", "fly/csv.h", "yyjson.h", "yxml.h", "utf8proc.h", "mpack.h",
        "monocypher.h", "zstd.h", "miniz.h", "yaml.h", "pcre2.h", "tree_sitter/",
        "lexbor/", "stb_image",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (n >= strlen(k[i]) && strstr(src, k[i]) != nullptr) return true;
    }
    return false;
}

static bool sdk_at(const char *root, char sdk[PATH_MAX], char lib[PATH_MAX]) {
    char hdr[PATH_MAX];
    snprintf(hdr, sizeof(hdr), "%s/include/fly/script.h", root);
    if (access(hdr, R_OK) != 0) return false;
    if (realpath(root, sdk) == nullptr) snprintf(sdk, PATH_MAX, "%s", root);
    snprintf(lib, PATH_MAX, "%s/build/libfly_script.a", sdk);
    return true;
}

static bool find_sdk(char sdk[PATH_MAX], char lib[PATH_MAX]) {
    if (sdk_at(".", sdk, lib)) return true;
    char exe[PATH_MAX] = { 0 };
#ifdef __APPLE__
    uint32_t sz = (uint32_t)sizeof(exe);
    if (_NSGetExecutablePath(exe, &sz) != 0) exe[0] = '\0';
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) exe[n] = '\0';
#endif
    if (exe[0] != '\0') {
        char resolved[PATH_MAX];
        if (realpath(exe, resolved) != nullptr) snprintf(exe, sizeof(exe), "%s", resolved);
        char *sl = strrchr(exe, '/');
        if (sl != nullptr) {
            *sl = '\0';
            char bundle[PATH_MAX];
            snprintf(bundle, sizeof(bundle), "%s/../Resources/script_sdk", exe);
            if (sdk_at(bundle, sdk, lib)) return true;
            if (sdk_at(exe, sdk, lib)) return true;
        }
    }
    sdk[0] = lib[0] = '\0';
    return false;
}

static fly_status_t run_capture(char **argv, const char *cwd, uint64_t timeout_ms, fly_cancel_t *cancel,
                                bool sandbox, fly_buf_t *out, int *exit_code, bool *timed_out, bool *aborted) {
    int p[2];
    if (pipe(p) != 0) return FLY_ERR_IO;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return FLY_ERR_IO;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (cwd != nullptr && cwd[0] != '\0') (void)chdir(cwd);
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);
        close(p[0]);
        close(p[1]);
#ifdef __APPLE__
        if (sandbox) {
            char root[PATH_MAX], git[PATH_MAX], home[PATH_MAX];
            char d_root[PATH_MAX + 8], d_git[PATH_MAX + 8], d_home[PATH_MAX + 8];
            fly_tool_sandbox_dirs(cwd, root, git, home);
            snprintf(d_root, sizeof(d_root), "ROOT=%s", root);
            snprintf(d_git, sizeof(d_git), "GIT=%s", git);
            snprintf(d_home, sizeof(d_home), "HOME=%s", home);
            /* The compiler takes 20+ arguments (include paths), so leave room for the whole list. */
            char *sargv[64];
            size_t si = 0;
            sargv[si++] = "sandbox-exec";
            sargv[si++] = "-D";
            sargv[si++] = d_root;
            sargv[si++] = "-D";
            sargv[si++] = d_git;
            sargv[si++] = "-D";
            sargv[si++] = d_home;
            sargv[si++] = "-p";
            sargv[si++] = (char *)fly_tool_sandbox_profile();
            for (size_t i = 0; argv[i] != nullptr && si + 1 < 64; i++) sargv[si++] = argv[i];
            sargv[si] = nullptr;
            execve("/usr/bin/sandbox-exec", sargv, environ);
            _exit(127);
        }
#endif
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    int fl = fcntl(p[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(p[0], F_SETFL, fl | O_NONBLOCK);
    uint64_t deadline = fly_monotonic_ms() + timeout_ms;
    bool eof = false;
    *timed_out = false;
    *aborted = false;
    while (!eof) {
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0] = (struct pollfd){ .fd = p[0], .events = POLLIN };
        int cfd = fly_cancel_fd(cancel);
        if (cfd >= 0) {
            pfds[1] = (struct pollfd){ .fd = cfd, .events = POLLIN };
            nfds = 2;
        }
        int pr = poll(pfds, nfds, 50);
        if (pr > 0 && (pfds[0].revents & (POLLIN | POLLHUP))) {
            char buf[4096];
            ssize_t n;
            while ((n = read(p[0], buf, sizeof(buf))) > 0) (void)fly_buf_append(out, buf, (size_t)n);
            if (n == 0) eof = true;
        }
        if (fly_cancel_is_cancelled(cancel)) {
            *aborted = true;
            break;
        }
        if (timeout_ms > 0 && fly_monotonic_ms() >= deadline) {
            *timed_out = true;
            break;
        }
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            char buf[4096];
            ssize_t n;
            while ((n = read(p[0], buf, sizeof(buf))) > 0) (void)fly_buf_append(out, buf, (size_t)n);
            close(p[0]);
            *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            return FLY_OK;
        }
    }
    if (*timed_out || *aborted) {
        (void)kill(-pid, SIGKILL);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        close(p[0]);
        *exit_code = 1;
        return FLY_OK;
    }
    {
        char buf[4096];
        ssize_t n;
        while ((n = read(p[0], buf, sizeof(buf))) > 0) (void)fly_buf_append(out, buf, (size_t)n);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        close(p[0]);
        *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    }
    return FLY_OK;
}

static fly_status_t set_json_result(fly_tool_result_t *out, bool ok, int exit_code, const char *text, bool is_error) {
    fly_buf_t b;
    fly_buf_init(&b);
    (void)fly_buf_append_fmt(&b, "{\"ok\":%s,\"exit\":%d,", ok ? "true" : "false", exit_code);
    fly_arena_t arena;
    fly_arena_init(&arena, 4096);
    fly_json_t *root = nullptr;
    bool parsed = text != nullptr && fly_json_parse(&arena, text, strlen(text), &root, nullptr, 0) == FLY_OK && root != nullptr;
    if (parsed) {
        (void)fly_buf_append_cstr(&b, "\"json\":");
        (void)fly_json_stringify(root, &b);
    } else {
        (void)fly_buf_append_cstr(&b, "\"stdout\":");
        (void)fly_json_write_escaped_string(&b, text != nullptr ? text : "", text != nullptr ? strlen(text) : 0);
    }
    fly_arena_destroy(&arena);
    (void)fly_buf_append_ch(&b, '}');
    fly_status_t st = fly_tool_result_set_text(out, b.data != nullptr ? b.data : "{}", is_error);
    fly_buf_free(&b);
    return st;
}

static fly_status_t script_run(const fly_tool_exec_ctx_t *ctx, bool sandbox, fly_tool_result_t *out, bool *blocked) {
    fly_tool_env_t *env = (fly_tool_env_t *)ctx->tool_ctx;
    const fly_json_t *src_n = fly_json_obj_get(ctx->args, "source");
    const fly_json_t *path_n = fly_json_obj_get(ctx->args, "path");
    const fly_json_t *to_n = fly_json_obj_get(ctx->args, "timeout");
    uint64_t timeout_ms = (to_n != nullptr && to_n->kind == FLY_JSON_NUMBER && to_n->as.number > 0)
                              ? (uint64_t)(to_n->as.number * 1000.0)
                              : 120000ull;

    char tmpdir[PATH_MAX] = "";
    char src_path[PATH_MAX] = "";
    bool wrote_tmp = false;
    const char *src_text = nullptr;
    size_t src_len = 0;
    char *owned_src = nullptr;
    if (src_n != nullptr && src_n->kind == FLY_JSON_STRING && src_n->as.string.len > 0) {
        src_text = src_n->as.string.ptr;
        src_len = src_n->as.string.len;
        if (!make_tmpdir(tmpdir)) return fly_tool_result_set_text(out, "Could not create a temporary directory for the script.", true);
        snprintf(src_path, sizeof(src_path), "%s/src.c", tmpdir);
        FILE *fp = fopen(src_path, "wb");
        if (fp == nullptr) {
            cleanup_tmp(tmpdir, nullptr, nullptr);
            return fly_tool_result_set_text(out, "Could not write temporary script.", true);
        }
        bool wok = fwrite(src_text, 1, src_len, fp) == src_len;
        fclose(fp);
        if (!wok) {
            cleanup_tmp(tmpdir, src_path, nullptr);
            return fly_tool_result_set_text(out, "Could not write temporary script.", true);
        }
        wrote_tmp = true;
    } else if (path_n != nullptr && path_n->kind == FLY_JSON_STRING && path_n->as.string.len > 0) {
        fly_tool_resolve_path(env != nullptr ? env->cwd : nullptr, path_n->as.string.ptr, src_path, sizeof(src_path));
        size_t n = 0;
        char *all = read_all(src_path, &n);
        if (all == nullptr) return fly_tool_result_set_text(out, "Could not read script path.", true);
        owned_src = all;
        src_text = all;
        src_len = n;
        if (!make_tmpdir(tmpdir)) {
            free(owned_src);
            return fly_tool_result_set_text(out, "Could not create a temporary directory for the script.", true);
        }
    } else {
        return fly_tool_result_set_text(out, "Provide source or path.", true);
    }

    char sdk[PATH_MAX], lib[PATH_MAX], bin[PATH_MAX];
    bool have_sdk = find_sdk(sdk, lib);
    bool need_lib = needs_script_lib(src_text, src_len);
    free(owned_src);
    if (need_lib && (!have_sdk || access(lib, R_OK) != 0)) {
        cleanup_tmp(tmpdir, wrote_tmp ? src_path : nullptr, nullptr);
        (void)set_json_result(out, false, 1,
                              "This script includes fly C script SDK headers, but the SDK (include/fly/script.h and "
                              "build/libfly_script.a) was not found in this workspace or next to this binary. Build it with `make script-lib` "
                              "(clang builds; ftlc builds omit the script libraries) or write plain C that does not "
                              "include the SDK headers.", true);
        return FLY_OK;
    }
    snprintf(bin, sizeof(bin), "%s/bin", tmpdir);

    char *cargv[32];
    size_t ci = 0;
    char i_inc[PATH_MAX], i_yy[PATH_MAX], i_yx[PATH_MAX], i_utf[PATH_MAX], i_mp[PATH_MAX], i_mo[PATH_MAX];
    char i_zs[PATH_MAX], i_mz[PATH_MAX], i_stb[PATH_MAX], i_ya[PATH_MAX], i_pc[PATH_MAX], i_ts[PATH_MAX], i_lx[PATH_MAX];
    cargv[ci++] = "cc";
    cargv[ci++] = "-std=c23";
    cargv[ci++] = "-O0";
    cargv[ci++] = "-w";
    if (have_sdk) {
        snprintf(i_inc, sizeof(i_inc), "-I%s/include", sdk);
        snprintf(i_yy, sizeof(i_yy), "-I%s/vendor/yyjson", sdk);
        snprintf(i_yx, sizeof(i_yx), "-I%s/vendor/yxml", sdk);
        snprintf(i_utf, sizeof(i_utf), "-I%s/vendor/utf8proc", sdk);
        snprintf(i_mp, sizeof(i_mp), "-I%s/vendor/mpack", sdk);
        snprintf(i_mo, sizeof(i_mo), "-I%s/vendor/monocypher", sdk);
        snprintf(i_zs, sizeof(i_zs), "-I%s/vendor/zstd", sdk);
        snprintf(i_mz, sizeof(i_mz), "-I%s/vendor/miniz", sdk);
        snprintf(i_stb, sizeof(i_stb), "-I%s/vendor/stb", sdk);
        snprintf(i_ya, sizeof(i_ya), "-I%s/vendor/libyaml/include", sdk);
        snprintf(i_pc, sizeof(i_pc), "-I%s/vendor/pcre2/src", sdk);
        snprintf(i_ts, sizeof(i_ts), "-I%s/vendor/tree-sitter/include", sdk);
        snprintf(i_lx, sizeof(i_lx), "-I%s/vendor/lexbor/source", sdk);
        cargv[ci++] = i_inc;
        cargv[ci++] = i_yy;
        cargv[ci++] = i_yx;
        cargv[ci++] = i_utf;
        cargv[ci++] = i_mp;
        cargv[ci++] = i_mo;
        cargv[ci++] = i_zs;
        cargv[ci++] = i_mz;
        cargv[ci++] = i_stb;
        cargv[ci++] = i_ya;
        cargv[ci++] = i_pc;
        cargv[ci++] = i_ts;
        cargv[ci++] = i_lx;
    }
    cargv[ci++] = src_path;
    if (need_lib && have_sdk && access(lib, R_OK) == 0) {
        cargv[ci++] = lib;
        cargv[ci++] = "-lm";
        cargv[ci++] = "-pthread";
    }
    cargv[ci++] = "-o";
    cargv[ci++] = bin;
    cargv[ci] = nullptr;

    fly_buf_t clog;
    fly_buf_init(&clog);
    int cexit = 1;
    bool cto = false, cab = false;
    /* Compile under the same sandbox: a #include must not read keys the run step cannot. */
    fly_status_t cst = run_capture(cargv, env != nullptr ? env->cwd : nullptr, timeout_ms, ctx->cancel, sandbox, &clog, &cexit, &cto, &cab);
    if (cst != FLY_OK || cexit != 0 || cto || cab) {
        bool cdenied = sandbox && !cto && !cab && cexit != 0 &&
                       clog.data != nullptr && strstr(clog.data, "not permitted") != nullptr;
        if (cdenied) {
            *blocked = true;
            append_sandbox_hint(&clog);
        }
        cleanup_tmp(tmpdir, wrote_tmp ? src_path : nullptr, bin);
        fly_status_t st = set_json_result(out, false, cto ? 124 : cexit, clog.data, true);
        fly_buf_free(&clog);
        return st;
    }
    fly_buf_free(&clog);

    char *rargv[12];
    size_t ri = 0;
    rargv[ri++] = bin;
    const fly_json_t *args_n = fly_json_obj_get(ctx->args, "args");
    if (args_n != nullptr && args_n->kind == FLY_JSON_ARRAY) {
        for (size_t i = 0; i < args_n->as.array.len && ri + 1 < 12; i++) {
            fly_json_t *it = args_n->as.array.items[i];
            if (it != nullptr && it->kind == FLY_JSON_STRING) rargv[ri++] = (char *)it->as.string.ptr;
        }
    }
    rargv[ri] = nullptr;

    fly_buf_t output;
    fly_buf_init(&output);
    int rexit = 1;
    bool rto = false, rab = false;
    (void)run_capture(rargv, env != nullptr ? env->cwd : nullptr, timeout_ms, ctx->cancel, sandbox, &output, &rexit, &rto, &rab);
    cleanup_tmp(tmpdir, wrote_tmp ? src_path : nullptr, bin);

    bool denied = sandbox && !rto && !rab && rexit != 0 &&
                  output.data != nullptr && strstr(output.data, "not permitted") != nullptr;
    if (denied) {
        *blocked = true;
        append_sandbox_hint(&output);
    }
    fly_buf_t capped;
    fly_buf_init(&capped);
    cap_output_text(env, output.data, output.len, &capped);
    fly_status_t st = set_json_result(out, rexit == 0 && !rto && !rab, rto ? 124 : rexit,
                                      capped.data != nullptr ? capped.data : "", rexit != 0 || rto || rab);
    fly_buf_free(&capped);
    fly_buf_free(&output);
    return st;
}

static fly_status_t tool_script_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    fly_tool_env_t *env = (fly_tool_env_t *)ctx->tool_ctx;
    bool blocked = false;
    fly_status_t st = script_run(ctx, ctx->sandbox, out, &blocked);
    if (blocked && env != nullptr && env->ask_unconfined != nullptr &&
        env->ask_unconfined(env->tls_ctx_owner, ctx->tool_call_id, ctx->args)) {
        st = script_run(ctx, false, out, &blocked);
    }
    return st;
}

fly_agent_tool_t fly_tool_script_make(fly_tool_env_t *env) {
    return (fly_agent_tool_t){
        .name = "script",
        .label = "Script",
        .description = "Compile and run a C program. Pass source or path. Optional args and timeout in seconds (default 120). "
                       "Include fly/script.h for JSON, parsers, tree-sitter, HTML, images, and crypto. "
                       "Returns JSON with ok, exit, and json or stdout. Use bash for project commands.",
        .parameters_json =
            "{\"type\":\"object\",\"properties\":{"
            "\"source\":{\"type\":\"string\",\"description\":\"C source to compile and run\"},"
            "\"path\":{\"type\":\"string\",\"description\":\"Existing .c file\"},"
            "\"args\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
            "\"timeout\":{\"type\":\"number\",\"minimum\":0.1,\"description\":\"Seconds before compile or run is killed; default 120\"}}}",
        .execute = tool_script_exec,
        .tool_ctx = env,
    };
}

FLY_EXPORT_MODULE(tool_script) = {
    .abi_version = FLY_ABI_VERSION,
    .name        = "script",
    .version     = FLY_VERSION,
    .kind_flags  = FLY_MOD_TOOL,
    .priority    = 12,
    .description = "Compile and run C scripts with fly/script.h",
    .init        = nullptr,
    .shutdown    = nullptr,
};
