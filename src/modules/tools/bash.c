#include "fly/guardrails.h"
#include "fly/module.h"
#include "fly/store.h"
#include "fly/trace.h"
#include "tool_common.h"

#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifdef __APPLE__
/* Reads and network stay open. Writes: the project, temp folders and package caches. Later rules win. */
static const char k_sandbox[] =
    "(version 1)(allow default)"
    "(deny appleevent-send lsopen job-creation)(deny process-exec (literal \"/bin/launchctl\"))" /* ways to start something outside */
    "(deny file-write*)"
    "(allow file-write* (subpath (param \"ROOT\")) (subpath (param \"GIT\")) (subpath \"/dev\") (subpath \"/private/tmp\")"
    " (subpath \"/private/var/tmp\") (subpath \"/private/var/folders\")"
    " (subpath (string-append (param \"HOME\") \"/Library/Caches\")) (subpath (string-append (param \"HOME\") \"/.cache\"))"
    " (subpath (string-append (param \"HOME\") \"/.npm\")) (subpath (string-append (param \"HOME\") \"/go/pkg\"))"
    " (subpath (string-append (param \"HOME\") \"/.cargo/registry\")) (subpath (string-append (param \"HOME\") \"/.cargo/git\")))"
    /* git runs programs named in these, later and unconfined */
    "(deny file-write* (subpath (string-append (param \"ROOT\") \"/.git/hooks\")) (literal (string-append (param \"ROOT\") \"/.git/config\"))"
    " (subpath (string-append (param \"GIT\") \"/hooks\")) (literal (string-append (param \"GIT\") \"/config\")))"
    /* keys and logins, including fly's own allow rules */
    "(deny file-read* file-write* (subpath (string-append (param \"HOME\") \"/.fly\")) (subpath (string-append (param \"HOME\") \"/.aws\"))"
    " (subpath (string-append (param \"HOME\") \"/.gnupg\")) (subpath (string-append (param \"HOME\") \"/.config/gh\"))"
    " (literal (string-append (param \"HOME\") \"/.netrc\")) (subpath (string-append (param \"HOME\") \"/.ssh\")))"
    "(allow file-read* (literal (string-append (param \"HOME\") \"/.ssh/config\")) (literal (string-append (param \"HOME\") \"/.ssh/known_hosts\")))";

/* A worktree keeps its commits in the main repo's .git. Followed only if that repo lists this worktree too. */
static bool worktree_git_dir(const char *dotgit, char out[PATH_MAX]) {
    char link[PATH_MAX + 16] = "", back[PATH_MAX + 16] = "", path[PATH_MAX + 32], real[PATH_MAX];
    FILE *f = fopen(dotgit, "r");
    if (f == nullptr) return false;
    bool ok = fgets(link, sizeof(link), f) != nullptr && strncmp(link, "gitdir: /", 9) == 0;
    fclose(f);
    if (!ok) return false;
    link[strcspn(link, "\n")] = '\0';
    snprintf(path, sizeof(path), "%s/gitdir", link + 8);
    f = fopen(path, "r");
    if (f == nullptr) return false;
    ok = fgets(back, sizeof(back), f) != nullptr;
    fclose(f);
    back[strcspn(back, "\n")] = '\0';
    if (!ok || realpath(back, real) == nullptr || strcmp(real, dotgit) != 0 || realpath(link + 8, out) == nullptr) return false;
    char *cut = strstr(out, "/.git/worktrees/");
    if (cut == nullptr) return false;
    cut[5] = '\0';
    return true;
}

/* The folders a confined command may write to. "/dev/null" stands for none. */
static void sandbox_dirs(const char *cwd, char root[PATH_MAX], char git[PATH_MAX], char home[PATH_MAX]) {
    const char *h = getenv("HOME");
    if (h == nullptr || realpath(h, home) == nullptr) snprintf(home, PATH_MAX, "/var/empty");
    snprintf(git, PATH_MAX, "/dev/null");
    if (cwd == nullptr || realpath(cwd, root) == nullptr) snprintf(root, PATH_MAX, "/dev/null");
    char top[PATH_MAX];
    snprintf(top, sizeof(top), "%s", root);
    for (char *s; (s = strrchr(top, '/')) != nullptr && s != top; *s = '\0') {
        if (strcmp(top, home) == 0) break;
        char dotgit[PATH_MAX + 8];
        struct stat st;
        snprintf(dotgit, sizeof(dotgit), "%s/.git", top);
        if (lstat(dotgit, &st) != 0) continue;
        if (S_ISREG(st.st_mode) && !worktree_git_dir(dotgit, git)) snprintf(git, PATH_MAX, "/dev/null");
        snprintf(root, PATH_MAX, "%s", top);
        break;
    }
    /* Working in the home folder or above it must not open up all of it. */
    size_t n = strlen(root);
    if (strcmp(root, "/") == 0 || (strncmp(home, root, n) == 0 && (home[n] == '/' || home[n] == '\0'))) snprintf(root, PATH_MAX, "/dev/null");
}
#endif

static fly_status_t bash_run(const fly_tool_exec_ctx_t *ctx, bool sandbox, fly_tool_result_t *out, bool *blocked) {
    fly_tool_env_t *env = (fly_tool_env_t *)ctx->tool_ctx;
    const fly_json_t *cmd_n = fly_json_obj_get(ctx->args, "command");
    if (cmd_n == nullptr || cmd_n->kind != FLY_JSON_STRING) {
        return fly_tool_result_set_text(out, "Missing required argument: command", true);
    }
    const fly_json_t *to_n = fly_json_obj_get(ctx->args, "timeout");
    uint64_t timeout_ms = (to_n != nullptr && to_n->kind == FLY_JSON_NUMBER && to_n->as.number > 0)
        ? (uint64_t)(to_n->as.number * 1000.0)
        : 120000ull;

#ifdef __APPLE__
    char root[PATH_MAX], git[PATH_MAX], home[PATH_MAX], d_root[PATH_MAX + 8], d_git[PATH_MAX + 8], d_home[PATH_MAX + 8];
    if (sandbox) {
        sandbox_dirs(env != nullptr ? env->cwd : nullptr, root, git, home);
        snprintf(d_root, sizeof(d_root), "ROOT=%s", root);
        snprintf(d_git, sizeof(d_git), "GIT=%s", git);
        snprintf(d_home, sizeof(d_home), "HOME=%s", home);
    }
#endif
    int out_pipe[2];
    if (pipe(out_pipe) != 0) {
        return fly_tool_result_set_text(out, "Failed to create stdout/stderr pipe", true);
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return fly_tool_result_set_text(out, "Failed to fork shell process", true);
    }

    if (pid == 0) {
        /* Child: own process group so cancel/timeout can kill the whole tree. */
        (void)setpgid(0, 0);
        if (env != nullptr && env->cwd != nullptr && env->cwd[0] != '\0') {
            (void)chdir(env->cwd);
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
#ifdef __APPLE__
        if (sandbox) {
            execl("/usr/bin/sandbox-exec", "sandbox-exec", "-D", d_root, "-D", d_git, "-D", d_home, "-p", k_sandbox,
                  "/bin/sh", "-c", cmd_n->as.string.ptr, (char *)nullptr);
            _exit(127); /* never fall back to running it unconfined */
        }
#endif
        execl("/bin/sh", "sh", "-c", cmd_n->as.string.ptr, (char *)nullptr);
        _exit(127);
    }

    close(out_pipe[1]);
    int fl = fcntl(out_pipe[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);

    fly_buf_t output;
    fly_buf_init(&output);
    uint64_t deadline = fly_monotonic_ms() + timeout_ms;
    bool aborted = false;
    bool timed_out = false;
    bool eof = false;
    uint64_t shown_at = 0;
    size_t shown_len = 0;

    while (!eof) {
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = out_pipe[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        int cfd = fly_cancel_fd(ctx->cancel);
        if (cfd >= 0) {
            pfds[1].fd = cfd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        uint64_t now = fly_monotonic_ms();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        int rem = (int)(deadline - now);
        if (rem > 250) rem = 250;
        int rc = poll(pfds, nfds, rem);
        if (fly_cancel_is_cancelled(ctx->cancel) || (nfds == 2 && (pfds[1].revents & POLLIN))) {
            aborted = true;
            break;
        }
        if (rc > 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[4096];
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) {
                (void)fly_buf_append(&output, buf, (size_t)n);
            }
            if (n == 0) eof = true;
        }
        /* Live output: the last 8 KB, at most ten times a second. */
        now = fly_monotonic_ms();
        if (ctx->on_update != nullptr && !eof && output.len > shown_len && now - shown_at >= 100u) {
            size_t from = output.len > 8192u ? output.len - 8192u : 0;
            if (from > 0) {
                const char *nl = memchr(output.data + from, '\n', output.len - from);
                if (nl != nullptr) from = (size_t)(nl + 1 - output.data);
            }
            fly_tool_result_t part = {};
            if (fly_tool_result_set_text(&part, output.data + from, false) == FLY_OK) ctx->on_update(&part, ctx->update_ctx);
            fly_tool_result_free(&part);
            shown_at = now;
            shown_len = output.len;
        }
    }

    if (aborted || timed_out) {
        (void)kill(-pid, SIGTERM);
        uint64_t grace_end = fly_monotonic_ms() + 300u;
        int st = 0;
        while (waitpid(pid, &st, WNOHANG) == 0 && fly_monotonic_ms() < grace_end) {
            poll(nullptr, 0, 20);
        }
        if (waitpid(pid, &st, WNOHANG) == 0) {
            (void)kill(-pid, SIGKILL);
            (void)waitpid(pid, &st, 0);
        }
        /* Keep what it printed, including anything written while shutting down. */
        char rest[4096];
        ssize_t rn;
        while (output.len < 4u * 1024u * 1024u && (rn = read(out_pipe[0], rest, sizeof(rest))) > 0) {
            (void)fly_buf_append(&output, rest, (size_t)rn);
        }
        close(out_pipe[0]);
        fly_trunc_result_t kept;
        (void)fly_truncate_tail(output.data != nullptr ? output.data : "", output.len, FLY_DEFAULT_MAX_LINES, FLY_DEFAULT_MAX_BYTES, &kept);
        fly_buf_free(&output);
        fly_buf_t msg;
        fly_buf_init(&msg);
        (void)fly_buf_append_fmt(&msg, "%s%s%s", kept.content != nullptr ? kept.content : "",
                                 kept.content != nullptr && kept.content[0] != '\0' ? "\n\n" : "", aborted ? "Command aborted" : "Command timed out");
        fly_status_t kst = fly_tool_result_set_text(out, msg.data != nullptr ? msg.data : "Command stopped", true);
        fly_buf_free(&msg);
        fly_trunc_result_free(&kept);
        return kst;
    }

    close(out_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? (128 + WTERMSIG(status)) : 1);

    fly_trunc_result_t tr;
    (void)fly_truncate_tail(output.data != nullptr ? output.data : "", output.len, FLY_DEFAULT_MAX_LINES, FLY_DEFAULT_MAX_BYTES, &tr);
    bool denied = output.data != nullptr && strstr(output.data, "not permitted") != nullptr;

    /* Shorten it only if the whole output is saved first, so nothing is lost. */
    char id[16] = "", filter[48] = "";
    size_t full_len = output.len;
    fly_store_t *store = env != nullptr ? env->store : nullptr;
    fly_buf_t small;
    fly_buf_init(&small);
    bool shorter = store != nullptr && !env->full_output && fly_compact_output(env->config, cmd_n->as.string.ptr, output.data, output.len, &small, filter) && small.len + 200u < output.len;
    if (shorter || (store != nullptr && tr.truncated)) {
        if (env->config == nullptr || fly_toml_get_bool(env->config, "guardrails.redact_secrets", true)) (void)fly_guardrails_redact_secrets(output.data, output.len);
        /* shortcut: only the last 4 MB are saved; store files instead if longer logs matter */
        size_t from = output.len > 4u * 1024u * 1024u ? output.len - 4u * 1024u * 1024u : 0;
        if (fly_store_output_put_cwd(store, output.data + from, output.len - from, env->cwd, id) != FLY_OK) id[0] = '\0';
    }
    if (shorter && id[0] != '\0') {
        fly_trunc_result_t st;
        if (fly_truncate_tail(small.data != nullptr ? small.data : "", small.len, FLY_DEFAULT_MAX_LINES, FLY_DEFAULT_MAX_BYTES, &st) == FLY_OK) {
            size_t before = tr.content != nullptr ? strlen(tr.content) : 0, after = strlen(st.content);
            char skey[64];
            snprintf(skey, sizeof(skey), "output_filters.%s.match", filter);
            bool is_custom = env->config != nullptr && fly_toml_get(env->config, skey) != nullptr;
            if (is_custom) snprintf(skey, sizeof(skey), "custom:%s", filter);
            else snprintf(skey, sizeof(skey), "%s", filter);
            (void)fly_store_output_saving_add(store, skey, before > after ? before : after, after);
            fly_trunc_result_free(&tr);
            tr = st;
        }
    }
    fly_buf_free(&small);
    fly_buf_free(&output);

    fly_buf_t final_text;
    fly_buf_init(&final_text);
    (void)fly_buf_append_cstr(&final_text, tr.content != nullptr ? tr.content : "");
    if (tr.truncated) {
        (void)fly_buf_append_fmt(&final_text, "\n\n[Output truncated: showing last %zu of %zu lines]", tr.output_lines, tr.total_lines);
    }
    if (exit_code != 0) {
        (void)fly_buf_append_fmt(&final_text, "%sCommand exited with code %d", final_text.len > 0 ? "\n\n" : "", exit_code);
        if (sandbox && denied) {
            *blocked = true;
            fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_WARN, "sandbox-deny",
                                  "sandbox blocked part of command (exit %d)", exit_code);
            (void)fly_buf_append_cstr(&final_text, "\n\nfly's sandbox limited this command: it can only write to the project, temp folders and package caches, and "
                                                   "cannot read saved keys. If it needs more, tell the user. The settings are sandbox_allowed and sandbox_auto in "
                                                   "~/.fly/config.toml.");
        }
    }

    if (id[0] != '\0') {
        size_t after_len = tr.content != nullptr ? strlen(tr.content) : 0;
        fly_trace_span_t os = {
            .bytes_in = full_len,
            .bytes_out = after_len,
            .cat = FLY_TRACE_CAT_DECISION,
            .status = FLY_TRACE_OK,
        };
        snprintf(os.title, sizeof(os.title), "output");
        snprintf(os.detail, sizeof(os.detail), "%s: %.1f KB -> %.1f KB (saved output:%s)",
                 filter[0] ? filter : "truncate", (double)full_len / 1024.0, (double)after_len / 1024.0, id);
        fly_trace_span_add(&os, nullptr, 0);
        /* The GUI reads this line back: see note_shortened(). */
        (void)fly_buf_append_fmt(&final_text, "\n\n[Output shortened from %.1f KB to %.1f KB. For all of it, read output:%s]",
                                 (double)full_len / 1024.0, (double)(tr.content != nullptr ? strlen(tr.content) : 0) / 1024.0, id);
    }

    fly_status_t st = fly_tool_result_set_text(out, final_text.data != nullptr ? final_text.data : "", exit_code != 0);
    fly_buf_free(&final_text);
    fly_trunc_result_free(&tr);
    return st;
}

static fly_status_t tool_bash_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {
    const fly_tool_env_t *env = (const fly_tool_env_t *)ctx->tool_ctx;
    bool blocked = false;
    fly_status_t st = bash_run(ctx, ctx->sandbox, out, &blocked);
    if (blocked && env != nullptr && env->ask_unconfined != nullptr && env->ask_unconfined(env->tls_ctx_owner, ctx->tool_call_id, ctx->args)) {
        st = bash_run(ctx, false, out, &blocked);
    }
    return st;
}

#ifdef __APPLE__
const char *fly_tool_sandbox_profile(void) {
    return k_sandbox;
}

void fly_tool_sandbox_dirs(const char *cwd, char *root, char *git, char *home) {
    sandbox_dirs(cwd, root, git, home);
}
#endif

fly_agent_tool_t fly_tool_bash_make(fly_tool_env_t *env) {
    return (fly_agent_tool_t){
        .name = "bash",
        .label = "Bash",
        .description = "Run a POSIX shell command (/bin/sh -c, not bash) in the workspace. Returns combined stdout+stderr and the exit code. "
                       "timeout is seconds before the process group is killed (default 120). "
                       "For a job that should keep running, start it detached, log to a file, and read the log later.",
        .parameters_json =
            "{\"type\":\"object\",\"required\":[\"command\"],\"properties\":{"
            "\"command\":{\"type\":\"string\",\"description\":\"POSIX sh command to run (/bin/sh -c)\"},"
            "\"timeout\":{\"type\":\"number\",\"minimum\":0.1,\"description\":\"Seconds before the command is killed; default 120\"}}}",
        .execute = tool_bash_exec,
        .tool_ctx = env,
    };
}

FLY_EXPORT_MODULE(tool_bash) = {
    .abi_version = FLY_ABI_VERSION,
    .name        = "bash",
    .version     = FLY_VERSION,
    .kind_flags  = FLY_MOD_TOOL,
    .priority    = 11,
    .description = "Run shell commands with process-group kill and tail truncation",
    .init        = nullptr,
    .shutdown    = nullptr,
};
