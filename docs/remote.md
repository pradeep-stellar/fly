# Remote SSH Servers & Headless RPC

`fly` supports running its headless core (`fly --mode rpc`) on a remote machine over SSH and attaching the local `fly` GUI to it as a thin window.

This uses **Option A (single persistent RPC session per server)**: one long-lived `ssh ... fly --mode rpc` process stays open while you switch remote folders and workspaces in place, browse remote directories, send prompts, stream responses live, and abort mid-stream.

---

## Architecture

```text
┌────────────────────────────────────┐           SSH pipes (stdin/stdout)          ┌────────────────────────────────────┐
│        Local Mac (fly GUI)         │  ─────────────────────────────────────────► │    Remote Host (fly --mode rpc)    │
│                                    │         JSONL RPC commands (requests)       │                                    │
│  • Settings -> Remote tab          │                                             │  • Runs tools, bash, edit, git     │
│  • Workspaces sidebar + picker     │  ◄───────────────────────────────────────── │  • Owns remote ~/.fly/fly.db       │
│  • Live streaming chat & tools     │    JSONL responses + agent_event stream     │  • Reads remote ~/.fly/config.toml │
│  • Saves [remotes.*] in local      │                                             │  • Spawns remote MCP / LSP / stdio │
│    ~/.fly/config.toml              │                                             │  • Async prompt worker + abort     │
└────────────────────────────────────┘                                             └────────────────────────────────────┘
```

### Design choices
- **No daemon, no open port, no custom TLS:** relies directly on OpenSSH (`ssh -T -o BatchMode=yes`), your existing SSH keys, and `~/.ssh/config` aliases (including `ProxyJump`, `IdentityFile`, and custom options).
- **No `sh -c` wrapping:** `gui_remote.c` invokes `ssh` directly via `posix_spawnp()` with `--` before the host target, and validates host/port/binary fields against whitespace, leading `-`, and shell metacharacters.
- **Dedicated reader thread + condvar multiplexer:** `gui_remote.c` runs one background thread that continuously reads JSONL lines from SSH `stdout`, routing `{"type":"response"}` frames to waiting RPC calls while forwarding live streaming events (`message_update`, `tool_execution_*`, `agent_settled`) directly into the GUI event queue without blocking UI rendering or concurrent `abort` / `fs_list_dirs` calls.
- **Async prompt execution on the remote server:** `src/modes/rpc.c` executes `fly_runtime_run_prompt()` on a worker thread so `stdin` stays responsive while streaming — meaning `abort`, `steer`, and `follow_up` take effect immediately mid-stream. All stdout writes use POSIX `flockfile`/`funlockfile` so JSONL lines never interleave.

---

## Quick Start

### 1. Prerequisites on the remote host
1. `fly` is installed on the remote machine (either on the non-interactive SSH `PATH`, or note its full path like `/usr/local/bin/fly`). Use a dynamically linked `clang` build. Static `ftlc` Linux binaries cannot resolve API hostnames (`DNS lookup failed`).
2. Passwordless SSH key auth works non-interactively (`BatchMode=yes` cannot prompt for passwords or passphrases):
   ```sh
   ssh user@devbox fly --version
   ```
3. API keys and any MCP/provider configuration are set on the remote host (env vars, remote `~/.fly/config.toml`, or remote `~/.fly/fly.db`). The remote process does not inherit the local GUI model settings.

### 2. Add and connect from the GUI
1. Open **Settings → Remote** (run `/remote`, or click **`+ SSH`** next to **Workspaces** in the left sidebar).
2. Fill in **Add Remote Server**:
   - **Name:** short identifier (`[a-zA-Z0-9_-]`), e.g. `devbox`
   - **SSH Host:** `user@host` or an alias from `~/.ssh/config`
   - **Port:** optional TCP port (leave blank for SSH default / config alias)
   - **Remote fly binary:** optional path (defaults to `fly`)
3. Click **`+ Add`** (or press `Enter`). Entries are written atomically to `~/.fly/config.toml`.
4. Click **`Test`** to verify SSH login + `fly --mode rpc` handshake (`get_state`).
5. Click **`Connect`**. The left sidebar opens on **Sessions**, the composer takes focus, and **Workspaces** shows a green status dot, the active remote path, remote workspaces, **`Browse folder`**, and **`Disconnect`**.

### 3. Switch remote folders / workspaces
- **Saved remote workspaces:** click any row under **Workspaces** to send `workspace_open { id }` and switch in place.
- **Remote folder picker:** click **`Browse folder`** to open `RemoteDirOverlay` (backed by `fs_list_dirs`). Use `↑ Up`, click subdirectories (`.git` repos are tagged `git`), toggle dotfiles, and click **`Use this folder`** to run `set_cwd`.
- On every `set_cwd` / `workspace_open`, the remote `fly` verifies the directory via `realpath()` + `stat()`, updates workspace association, checks remote `project_trust`, rebuilds the system prompt (`AGENTS.md`, memory scope), and calls `fly_runtime_mcp_reload()`.

### 4. Stream prompts and stop mid-stream
- The left sidebar **Sessions** tab groups rows by host: **Local**, then each configured remote under its hostname. Click a remote hostname to connect. Once connected, that host lists sessions from `list_sessions`; click a row to `switch_session` and replay `get_messages`. **+**, `/new`, and `Cmd+N` create a remote session. Click the composer first if Settings still has keyboard focus.
- Typing in the composer and hitting **Send** sends `{"type":"prompt","message":"..."}` over SSH instead of invoking your local runtime.
- Text deltas, thinking deltas, tool start/update/end pills, and errors stream live into the chat window.
- When the remote turn finishes (or fails / disconnects), `agent_settled` ends streaming and re-parses completed Markdown, code blocks, diffs, and SVGs.
- Clicking **Stop** (or pressing `Esc`) sends `{"type":"abort"}` immediately to the remote agent loop.
- In `ask` mode, remote tools emit `approval_request`; the local Approval overlay answers with `approval_response`.
- The **X-ray** drawer loads remote turns over `trace_list` / `trace_get`.

---

## Configuration Reference (`~/.fly/config.toml`)

Remote servers are persisted under `[remotes.<name>]`:

```toml
[remotes.devbox]
host        = "alice@dev.example.com"  # required: user@host or ~/.ssh/config alias
port        = "2222"                   # optional: numeric port 1..65535 (omitted if default 22)
fly_bin     = "/opt/fly/bin/fly"       # optional: defaults to "fly"
default_cwd = "/home/alice/repo"       # optional: sent via set_cwd right after connect
```

### Field validation (`src/modes/runtime.c`)
- `name`: 1–63 chars, `[a-zA-Z0-9_-]` only.
- `host`: 1–191 chars, must not start with `-`, no whitespace, control chars, or shell metacharacters (`; | & $ \` ' " \`).
- `port`: empty or digits `1`–`65535`.
- `fly_bin`: empty (defaults to `fly`) or 1–191 chars, must not start with `-`, only `[a-zA-Z0-9/._-~]`.
- `default_cwd`: optional remote folder; `~` is expanded by the remote process using its `$HOME`.

---

## Data, Trust & MCP Model

There are **two separate `fly.db` files** — SQLite is never mounted or synced over SSH, keeping WAL mode strictly single-host:

| Data | Local (`~/.fly/fly.db` / `config.toml`) | Remote (`~/.fly/fly.db` / `config.toml`) |
| --- | --- | --- |
| Saved SSH server list (`[remotes.*]`) | ✅ Local `config.toml` | — |
| Remote sessions, `entries`, `entries_fts` | — | ✅ Remote `fly.db` |
| Remote workspaces & pins | — | ✅ Remote `fly.db` |
| Remote traces (`trace_turns` / `trace_events`) | — | ✅ Remote `fly.db` |
| Remote `project_trust`, `allow_rules`, `memories` | — | ✅ Remote `fly.db` |
| Remote MCP / stdio tools / LSP servers | — | ✅ Remote `config.toml` |
| Provider API keys used for remote turns | — | ✅ Remote env / remote `fly.db` |

### Local-only MCP servers
Local MCP servers running on your Mac (e.g., Chrome DevTools, local desktop apps) are **not** automatically visible to remote sessions. To expose an HTTP/SSE local MCP server to a remote session today, use an SSH reverse tunnel (`ssh -R`).

---

## Headless RPC Protocol Reference (`fly --mode rpc`)

Transport is strict **LF-delimited JSONL** over `stdin` (commands) and `stdout` (responses & streaming events). Each request may carry an optional string `"id"`, which is echoed back on the matching `"response"` line.

### Response envelopes
```json
{"id":"r1","type":"response","command":"get_state","success":true,"data":{...}}
{"id":"r2","type":"response","command":"set_cwd","success":false,"error":"Directory not found or inaccessible"}
```

### Commands

| Command | Request fields | Response `data` |
| --- | --- | --- |
| `get_state` | — | `{ sessionId, dbPath, cwd, workspaceId, workspaceName, sessionName, model: { provider, id }, thinkingLevel, isStreaming, messageCount }` |
| `get_messages` | — | `{ messages: [...] }` |
| `get_entries` | — | `{ entries: [{ id, text }] }` |
| `prompt` | `message` (string) | `{ disposition: "started" }` (returns immediately; events stream asynchronously, ending with `agent_settled`) |
| `steer` | `message` (string) | `null` (queues steering message mid-stream) |
| `follow_up` | `message` (string) | `null` (queues follow-up message mid-stream) |
| `clear_queue` | — | `null` |
| `abort` | — | `null` (aborts the active remote prompt immediately) |
| `set_model` | `provider?`, `modelId` | `null` |
| `set_thinking_level` | `level` | `null` |
| `get_available_thinking_levels` | — | `{ levels: [...] }` |
| `set_session_name` | `name` | `null` |
| `new_session` | — | `{ cwd, workspaceId, workspaceName, sessionId }` (refused while streaming) |
| `switch_session` | `sessionId` | `{ cwd, workspaceId, workspaceName, sessionId }` (refused while streaming) |
| `set_cwd` | `path` (`~` expanded) | `{ cwd, workspaceId, workspaceName, sessionId }` (updates workspace & reloads MCP) |
| `workspace_list` | — | `{ workspaces: [{ id, name, rootPath }] }` |
| `workspace_open` | `id` | `{ cwd, workspaceId, workspaceName, sessionId }` (switches in place & reloads MCP) |
| `fs_list_dirs` | `path?`, `showHidden?` | `{ path, parent, dirs: [{ name, isGit }] }` (max 256 dirs, sorted) |
| `list_sessions` | `limit?` (1–200) | `{ sessions: [{ id, name, cwd, workspaceId, updatedAtMs }] }` |
| `set_approval_mode` | `enabled` (bool) | `{ enabled }` — when true, `ask`-mode tools emit `approval_request` and wait |
| `approval_response` | `id`, `decision` (`no`/`once`/`exact`/`prefix`/`tool`), `session?` | `null` |
| `trace_list` | `sessionId?`, `limit?` (1–200) | `{ turns: [{ id, sessionId, model, status, promptHash, startedMs, durationUs, ttftUs, inTokens, outTokens, cacheRead, droppedSpans }] }` |
| `trace_get` | `turnId` | full persisted turn: metadata, `promptHash`, timings, tokens, and `events[]` spans |
| `search` | `query` (FTS5) | `{ hits: [{ entryId, sessionId, snippet }] }` |

### Streaming events (`stdout`)

| Event `type` | Key fields | Mapped GUI event |
| --- | --- | --- |
| `approval_request` | `id`, `tool`, `argsJson`, `cwd`, `prefix`, `canExact`, `canTool`, `unconfined` | local Approval overlay; GUI replies with `approval_response` |
| `agent_start` | — | marks connection streaming |
| `turn_start` | — | — |
| `message_start` | `message` | — |
| `message_update` | `usage`, `assistantMessageEvent: { type: "text_delta" \| "thinking_delta" \| ..., delta }` | `UI_EV_TEXT_DELTA` / `UI_EV_THINKING_DELTA` |
| `message_end` | `message` (includes `errorMessage` on failure) | `UI_EV_ERROR` (if `errorMessage` present) |
| `tool_execution_start` | `toolCallId`, `toolName`, `args` | `UI_EV_TOOL_START` |
| `tool_execution_update` | `toolCallId`, `toolName`, `partialResult` | `UI_EV_TOOL_UPDATE` |
| `tool_execution_end` | `toolCallId`, `toolName`, `result`, `isError`, `durationMs?` | `UI_EV_TOOL_END` |
| `turn_end` | `message`, `toolResults` | — |
| `agent_end` | `messages`, `willRetry` | — |
| `agent_settled` | `aborted` (bool) | `UI_EV_RUN_DONE` (always emitted when prompt thread exits) |

If SSH drops unexpectedly while streaming, `gui_remote.c`'s reader thread emits a synthetic `FLY_REM_EV_SETTLED` with `is_error = true` and `"SSH connection closed"` so the UI never stays stuck in a streaming state.

---

## Troubleshooting

| Symptom | Cause & Fix |
| --- | --- |
| `SSH timed out or closed` on **Test** / **Connect** | Verify `ssh -T -o BatchMode=yes user@host fly --mode rpc` works in your terminal. Add your key to `ssh-agent` (`ssh-add`) if it has a passphrase. |
| `fly: command not found` (shows as closed pipe) | Non-interactive SSH shells often skip `.zshrc`/`.bashrc` `PATH` additions. Set **Remote fly binary** to the full path (e.g. `/usr/local/bin/fly`). |
| `Already streaming` | One remote prompt runs at a time per SSH connection. Click **Stop** (or wait for `agent_settled`) before sending the next prompt. |
| Remote tools blocked in `ask` mode | The GUI enables `set_approval_mode` on connect and shows the local Approval overlay for each `approval_request`. A raw `fly --mode rpc` client that never enables approval mode still blocks tools that would ask. |
| `Directory not found or inaccessible` | Ensure the remote path exists and is readable by the SSH user; `~` expands against the remote `$HOME`. |

### Manual smoke test (no SSH required)
You can verify the full RPC protocol locally over pipes:

```sh
printf '{"id":"1","type":"get_state"}\n{"id":"2","type":"fs_list_dirs","path":"."}\n{"id":"3","type":"set_cwd","path":"/tmp"}\n{"id":"4","type":"workspace_list"}\n{"id":"5","type":"list_sessions","limit":5}\n{"id":"6","type":"trace_list","limit":5}\n{"id":"7","type":"set_approval_mode","enabled":true}\n' \
  | ./build/fly --mode rpc --no-session --no-tools
```

---

## Current Limitations & Future Work

- **Image attachments & diff/changes panel:** remote file changes panel and remote image attachments are not routed over SSH yet.
- **`/trace` summary/export** reads the local `fly.db`. Remote turns are inspected in the X-ray drawer (`trace_list` + `trace_get`).
- **Local-to-remote MCP proxy:** only remote MCP servers (configured on the remote host) are invoked automatically.
- **Single-session-per-connection:** one active remote stream per SSH connection; switching between multiple remote sessions concurrently would need per-event `sessionId` tagging.
