# fly Commands & Shortcuts

## CLI Usage

```sh
fly [options] [prompt...]
fly --docs                         # list embedded docs
fly --docs search <query>          # FTS5 ranked search across embedded docs
fly --docs <doc-name>              # print a specific embedded doc
fly search <fts5-query> [--db p]   # search session history in SQLite FTS5
fly export <session-id> [--format jsonl|markdown|html|json|docx] [--out <path>] [--db <path>]
fly trace [summary|export] [--session <id>] [--limit <n>] [--out <path>] [--db <path>]
fly script [--cc ftlc|cc] <file.c> [args...]  # run pure-C script (ftlc run -O0; cc + libfly_script.a for fly/script.h)
fly script examples/json_keys.c [file.json]  # example: print top-level keys of a JSON object
# more examples and sample data: examples/README.md
fly rebuild [--dry-run]            # rebuild binary from fly.modules
fly --list-modules [--json]        # list compiled-in C modules
fly --build-info [--json]          # show compiler, target, manifest hash
```

Common flags:
- `-p, --print` — run one prompt and print the final response
- `--mode <print|json|rpc|gui>` — output/UI mode (defaults to `gui` when built with GUI support)
- `--provider <name>` / `--model <id>` / `--base-url <url>` / `--api-key <key>`
- `--thinking <off|minimal|low|medium|high|xhigh|max>`
- `--tools <csv>` / `--no-tools` — restrict or disable built-in tools
- `-c, --continue` / `--session <id>` / `--fork <id>` / `-n, --name <name>`

## GUI Slash Commands

Typing `/` at the start of the prompt box opens the live slash-command autocomplete popup (`Up`/`Down`, `Tab` autocomplete, `Enter` run, `Esc` dismiss).

- `/help` — show the categorized Markdown quick-reference guide (commands, models, git, visuals & shortcuts)
- `/tour [reset]` — open the five-step tour in the side drawer: ask, approve, review the diff, rewind, commit. A step is ticked when you really do it. `reset` clears progress and brings the setup cards back
- `/extend-demo` — show the step-by-step walkthrough for adding a pure-C23 module to `fly.modules` and recompiling with `fly rebuild`
- `/reload` — rebuild from `fly.modules`, run the self-tests, and hot-restart `fly` in place (also in the `...` top-bar menu); session state is preserved across the restart
- `/hot [ext/mod.c]` — flicker-free hot reload of a single extension module (e.g. `ext/mini_*.c`) without a full rebuild; `/app` mini-apps reload automatically
- `/config` (or `/settings`) — open Settings modal (saved provider profiles, live searchable `/v1/models` pickers for Model ID & Aux Model with `Up`/`Down`/`Enter`, MCP servers, theme, vibe, high-contrast syntax theme, and SQLite API keys)
- `/docs [search <query> | <name>]` — browse or search embedded documentation offline
- `/export [markdown|html|json|docx] [path]` — open the Export dialog (format pills, folder picker, rename) or write directly when `[path]` is given (`~` is your home folder; a relative path starts in the workspace)
- `/favorites` (or `/favs`) — reverse-chronological summary page of starred blocks with `Jump`, `Copy`, and `Remove`
- `/new` — start a new SQLite session
- `/cwd [folder]` — switch active workspace folder (opens folder picker if omitted), update session `cwd`, and load `AGENTS.md`/`CLAUDE.md`
- `/workspace [add [name] [path]|list|open <name>|attach [name]|detach|edit <field> <value>|delete <name>]` — manage first-class workspaces stored in SQLite (`workspaces` table, `/workspaces` lists them). Workspace sessions inherit `model`, `thinking`, and `mode` defaults, share `ws:<id>` memories and canonical-root trust, and survive workspace deletion as **Independent** sessions (`ON DELETE SET NULL`). `edit` accepts `name`, `model`, `thinking`, `mode`, `verify`, or `notes`. Switch via `Cmd+K` → `ws:` or click the footer folder pill once a workspace exists
- `/fork` — fork the current session into a new branch (also available via right-click → **Fork from here**)
- `/compact [focus notes]` — summarize older conversation turns into a compaction entry. It also runs automatically if the conversation would no longer fit the model context window. It runs in the background: prompts you send meanwhile are queued, and `Esc` or `Stop` cancels it
- `/stats [reset]` — display session token/cost stats (estimated from a built-in price table, including cached tokens; models not in the table show no price), a native model usage bar chart, a 14-day daily token sparkline, how much short output saved, and optional `daily_budget_usd` warning; `/stats reset` clears saved short-output statistics
- `/ctx` (or `/context`) — open the visual Context Inspector slide-out drawer with proportional per-bucket token bars (`System`, `AGENTS.md`, `Plan & Memory`, `User`, `Assistant`, `Tool outputs`, `Images`) and one-click `Compact` (also click `ctx %` in the bottom status bar)
- `/app [inline] [name [args]]` — open a live native `FLY_MOD_UI` mini-app in the persistent side drawer (or inline in chat with `inline`); buttons with `on_action` execute instantaneously in-process in C without an LLM round-trip, and hot-reload automatically on `/hot`
- `/apps` — list all installed `FLY_MOD_UI` live mini-apps (includes built-in **`repo-pulse`** dashboard showcase from `ext/mini_repo_dash.c`)
- `/map [subdir]` — generate a compact `tree-sitter` symbol outline of the workspace (C/Python/JS)
- `/rewind [apply]` — preview (`git diff --stat`) or restore workspace files to the latest shadow-git turn checkpoint (saves a safety snapshot first; hover any user prompt for per-turn **Rewind** combining file + DAG fork)
- `/worktree [on|off|status|diff|clean]` — isolate 2×2 parallel panes in lightweight `git worktree` checkouts under `.fly-worktrees/<slot>` on branch `fly/<slot>` (shown as `Isolated` in 2×2 headers; merge or drop directly from `/changes`). `Drop` and `clean` ask first and say how many changes would be lost
- `/short-output [on|off]` — shorten long command output before the model reads it (on by default; without an argument it switches). It applies to every pane from the next command and is saved to `config.toml`; the **Control** tab shows its state
- `/mode [auto|ask|readonly]` — set tool approval mode (`auto`, prompt before `bash`/`script`/`write`/`edit` and MCP tools, or block mutations). It applies to every pane and is saved to `config.toml`; also click the mode in the bottom status bar
- `!command` — run a shell command in the current folder, without the model. Output appears live, and `Ctrl+C` stops it. The model does not see the command or its output, tool approval and guardrails do not apply, and programs that need a real terminal (`vim`, `top`, password prompts) will not work
- Model `bash` tool — runs `/bin/sh -c` (not bash). `timeout` is seconds before the process group is killed (default 120). Raise it for a long job, or start the job detached, log to a file, and read the log later. Before each model call the model also sees a `[meter]` line with call number, context used against the window, turn and session tokens/cost, and elapsed time; the line is request-only, not session history
- Model `script` tool — compile and run a C program (`source` or `path`, optional `args` and `timeout`). Use it for parse, transform, and inspect work with `fly/script.h`. The result is JSON: `ok`, `exit`, and `json` or `stdout`; output is capped like `bash` and saved as `output:<id>` when truncated. `bash` remains the path for project commands
- `/stop` — stop every running agent, including all 2×2 panes. Queued prompts wait until you continue
- `/xray [full|meta|clear]` — open the right-hand **X-ray** drawer for turn traces (persisted in SQLite `trace_turns`/`trace_events` with 30-day rolling retention and live in-memory view while streaming; also loads remote traces when connected via SSH). Sections appear in order: **Decisions & Safety** (expanded by default), **Wire Payloads** (metadata + `wire_sha256` always on; `full` captures redacted request JSON up to 64 KB, deduplicated in `blobs`), and **Performance & Cost** (TTFT, tokens, cache, est. cost, and long-prompt pricing-cliff warnings). Shows `prompt <hash>` and warns when `dropped_spans > 0`. Also click **X-ray** on any hovered user prompt
- `/trace [all|export [path]]` — show a tuning summary over persisted traces (avg TTFT, cache-hit %, prompt-hash changes, errors, dropped spans) or export neutral JSONL (CLI: `fly trace [summary|export] [--session <id>] [--limit <n>] [--out <path>] [--db <path>]`)
- `@file` — type `@` in the prompt box to fuzzy-insert a workspace file path
- `/title [custom name]` — summarize the session into a short title using the active LLM, or set a custom name (unnamed sessions also auto-title after 2 interactions)
- `/theme [system|dark|light]` — follow OS appearance or lock dark/light mode (persisted in `~/.fly/config.toml`)
- `/vibe [crisp|warm]` — switch between Crisp (Linear/Raycast cool slate) and Warm (Claude/Craft editorial) visual styles (persisted as `style` in `~/.fly/config.toml`)
- `/syntax [name]` — choose a high-contrast syntax highlighting theme (`auto`, `tokyo-night`, `github-dark`, `dracula`, `gruvbox-dark`, `catppuccin-mocha`, `github-light`, `solarized-light`, `catppuccin-latte`, `gruvbox-light`; also selectable in `/config`)
- `/clear` — clear visible blocks from the stream
- `/model <provider> <model>` — switch active provider and model
- `/providers` — list all saved named provider profiles
- `/provider <name>` — switch to a saved provider profile (add/edit/delete in `/config`)
- `/models` — open the searchable Provider & Model Picker overlay (also click the model pill in the bottom status bar) and fetch live `/v1/models` entries
- `/changes` (or `/diff-ws`) — open the Workspace Changes git panel (Unstaged / Staged tabs, untracked files, async Stage / Unstage / Stage All, per-hunk Revert, and Commit; refreshes asynchronously and auto-updates after `edit`/`write`/`bash`)
- `/tree` — render a visual pan/zoom DAG of recent sessions and forks from SQLite (click any node to switch to that session)
- `/sessions [bar]` — open the unified `Cmd+K` session & command switcher (or show the outline with `/sessions outline`)
- `/find` — open Find-in-Session bar (`Cmd+Shift+F`) to highlight and jump between matching blocks in the active conversation
- `/history [import|test|clear]` — search what you typed before (same as `Ctrl+R`)
  - `/history import [file]` — copy in your shell history, with recognized secrets removed first. Without a file it uses `$HISTFILE`, `~/.zsh_history` or `~/.bash_history`. Importing again replaces the earlier import. fish is not supported.
  - `/history test` — replay your last 500 shell commands and show how often the suggestion would have been right
  - `/history clear` — erase it all, including imported commands; sessions are kept
- `/queue <prompt>` — queue a follow-up prompt to run automatically after the current streaming turn finishes (also click `Queue` next to `Stop`)
- `/skills` — discover `SKILL.md` skills across `~/.{fly,claude,codex,opencode,agents}/skills/` and `<project>/.{fly,claude,codex,opencode,agents}/skills/`
- `/plan [clear]` — view or clear the persistent per-session SQLite task checklist (`plan_items`)
- `/memory [search <q> | set <key> <val> | del <key>]` — list, FTS5-search, save, or delete cross-session persistent memories (`memories` / `memories_fts`)
- `/lsp` — list connected LSP servers configured under `[lsp] commands`
- `/allow [remove <id>|clear]` — list what may run without asking in `ask` mode, or remove rules
- `/templates` / `/template <name>` (or `/t <name>`) / `/template save <name> <text>` / `/template del <name>` — list saved prompt templates, put one in the composer, save a new one (the text can continue on the next line), or remove one. Write `{name}` in a template for a part to fill in: the first one is selected when you insert it, and Tab goes to the next. Templates with a secret in them are refused
- `/guardrails` — inspect active `[guardrails]` bash deny patterns, protected paths, and secret redaction status
- `/logs` (or `/debug`) — open the live right slide-out Debug Logs drawer (level filters, copy, clear; also under **View → Debug Logs**)
- `/mcp [resources|read <server> <uri>|prompts|reload]` — list connected MCP (JSON-RPC 2.0 over stdio) servers & tools, inspect resources/prompts, or reload configured `[mcp]` servers (also editable in `/config`)
- `/remote` — open **Settings → Remote** to add, test, connect, and disconnect SSH servers running `fly --mode rpc` (Option A in-place remote folder/workspace switching and live prompt streaming; see [remote.md](remote.md))
- `/trust [allow|deny]` — view or set SQLite project trust decision for the active workspace
- `/delete-session` — delete the current session and switch to the latest remaining one (`Undo` is offered for 10 seconds)
- `/split` (or `/2x2`) — toggle the 2x2 split-session workspace (an empty pane has `Open...` and `+ New`)
- `/thinking <level>` — change thinking level
- `/widget`, `/chart`, `/viz`, `/charts`, `/graph`, `/table` — insert interactive visual blocks (`As Chart` converts tables to native charts; `Bar`/`Line` toggles chart mode)
- `/svg`, `/image`, `/md`, `/indic`, `/diff` — insert media, rich Markdown, 9-script Indic, or diff demos

## Keyboard Shortcuts (GUI)

- `Cmd+K` — open the palette: fuzzy search over commands and sessions, with shortcuts shown (`Up`/`Down`, `Enter`, `Esc`)
- `Cmd+B` — show or hide the left sidebar (`Outline` / `Control` / `Sessions`)
- `Cmd+Option+B` — show or hide the right drawer (**View → Toggle Artifact Drawer**)
- `Cmd+Option+Shift+B` — maximize or restore the right drawer (**View → Maximize / Restore Drawer**)
- `Ctrl+C` — stop what is running; when nothing is, clear the line (it stays in history)
- `Ctrl+R` — search input history, this folder first (kept across launches; start a line with a space to leave it out). Add `failed:`, `today:` or `in:<folder>` to narrow it, for example `failed: in:fly docker`. If nothing matches, small typing slips are allowed
- `Right` / `End` / `Tab` — on a `!` line, take the grey suggestion; `Option+Right` takes one word. With only `!` typed, it suggests a fix if the last command here failed, or else what you usually run next. Nothing runs until you press `Enter`
- `Page Up` / `Page Down` — scroll the conversation
- `Cmd+=` / `Cmd+-` / `Cmd+0` — larger, smaller or normal text (saved)
- `Cmd+Enter` / `Ctrl+Enter` — allow the tool request on screen (`Esc` denies it; plain `Enter` does nothing)
- When a prompt looks like it contains a password or key, fly asks before sending it: `Cmd+Enter` / `Ctrl+Enter` sends it anyway, `Esc` goes back to editing, plain `Enter` does nothing
- `Cmd+1`–`Cmd+4` — switch to 2x2 session pane 1–4 (opens 2x2 grid if single view)
- `Cmd+Shift+Enter` — maximize / restore the active 2x2 session pane (preserves all 4 panes)
- `Cmd+F` — search all sessions by name and by text (right-click a result to rename, fork or delete it)
- `Cmd+Shift+F` — open inline Find-in-Session bar (`Enter`/`Down` next, `Shift+Enter`/`Up` prev, `Esc` close)
- `Cmd+N` — start a new SQLite session
- `Cmd+A` — select all in active input (or select active block if prompt is empty)
- `Cmd+C` / `Cmd+X` / `Cmd+V` — copy / cut / paste (exact selection slice supported in stream and inputs)
- `Shift` + arrows / line / word jumps — extend selection
- `Ctrl+A` / `Cmd+Left` / `Home` — start of line
- `Ctrl+E` / `Cmd+Right` / `End` — end of line
- `Cmd+Up` / `Cmd+Down` — start / end of buffer
- `Option+Left` / `Option+Right` — previous / next word boundary
- `Ctrl+B` / `Ctrl+F` — previous / next grapheme cluster (Indic-safe)
- `Up` / `Down` / `Ctrl+P` / `Ctrl+N` — vertical wrapped-line movement or prompt history (your unsent draft is kept at the end)
- `Ctrl+K` — kill to end of line
- `Ctrl+U` / `Cmd+Backspace` — kill to start of line
- `Ctrl+W` / `Option+Backspace` — delete previous word
- `Option+Delete` — delete next word
- `Ctrl+Y` — yank kill-ring text
- `Ctrl+D` / `Ctrl+H` — forward delete / backspace
- `Ctrl+L` — clear the screen (scroll up to see earlier messages)
- `Shift+Enter` — insert newline in prompt box
- `Enter` — send prompt (or accept slash popup item)
- `Esc` — dismiss popup/modal, abort active stream, or quit

## Interactions

- **First-run setup:** An empty session shows three setup cards (choose a folder, connect and test a model, choose how much fly can do alone) until the first reply works, plus **Explain this repo** and **Review my changes**.
- **Approvals:** In `ask` mode the request shows the full command, file or diff and the folder it runs in. Scroll to read all of it. Commands that only read run without asking, and **Always allow** covers the exact command, anything starting with its first words, or an MCP tool. A tool that ran unasked shows `allowed:` and the reason. See "Tool Approval Mode" in the configuration docs.
- **Undo:** Deleting a session, rewinding files and reverting a hunk offer `Undo` for 10 seconds.
- **Following the reply:** The stream follows new output only while you are at the bottom. Scroll up to read, then click **Jump to latest**.
- **Top bar:** `Changes`, `Split`, and a `...` menu with the palette, pinned item, favorites, tour and settings.
- **Clickable URLs & file paths:** `http://`, `https://`, `file://`, Markdown `[label](url)` links, inline code pills, and existing local paths (`~/`, `/abs/`, relative) open via `SDL_OpenURL()` on click (drag-select still works without opening).
- **Drag-and-drop:** Drop `.png`/`.jpg`/`.jpeg`/`.bmp`/`.gif`/`.tga` images (decoded via `stb_image`, persisted in SQLite `blobs`), `.svg` files (rendered via NanoSVG), `.docx`/`.xlsx`/`.pptx`/`.zip` archives (text/listing extracted via `miniz`), or any other file (inserts its path into the prompt).
- **Clipboard image paste:** Pressing `Cmd+V` inside the prompt box decodes PNG/JPEG/BMP/GIF clipboard images into SQLite `blobs` and renders them inline.
- **Right-click block menu:** Right-click any stream block for **Copy text**, **Save As...**, **Favorite / Unfavorite**, **Pin to drawer**, **Render as chart** (for tables), **Fork from here**, or **Delete block**.
- **Bottom status bar:** Shows clickable workspace `cwd` and git branch on the left; clickable model picker, tool mode, thinking level, context / cost stats, and live status/streaming `tok/s` on the right.
- **Resizable panes & native cursors:** Drag the handle between two panes to resize them: the outline, the drawer, and the columns and rows of the split view. Double-click a divider for its default size. Sizes are kept in `~/.fly/pane_sizes.toml`; cursors switch automatically between arrow, I-beam, hand, and resize arrows.
- **Streaming controls:** Status pill shows live elapsed time and approx `tok/s`; `Edit`, `Regen`, and `Rewind` on user prompt blocks branch non-destructively strictly before that turn in SQLite (`Rewind` also restores workspace files from the turn's shadow-git snapshot and saves a safety checkpoint first); `Queue` appends follow-up prompts to run automatically when a turn completes (in `2x2` mode, busy slots queue automatically).
- **Outline:** The left sidebar lists your prompts in this session, with the files changed and any errors under each one. Click an entry to jump to it. Files changed by shell commands or MCP tools are not listed. In the split view it follows the active pane, and a click maximizes that pane.
- **Control:** The sidebar's second tab shows what applies to this conversation. **Global** lists the agent tools, loaded `AGENTS.md`/`CLAUDE.md` files (click one to open it), MCP servers, `SKILL.md` skills (click one to open it), prompt templates (click one to put it in the composer), and the session defaults (model, thinking, tool mode, short output, prompt caching). **This Project** shows the folder, its trust decision, what this session pins, memories and `/allow` rules for the folder. **Inherited** summarizes which of these come from Global, and **Backup** copies the database and `config.toml` to `~/.fly/backups/<time>/`. Rows expand in place, and buttons open the matching command (`/allow`, `/guardrails`, `/mcp`, `/skills`, `/config`, `/mode`, `/short-output`, `/trust`, `/cwd`). Counts refresh when you switch back to the tab.
- **Sessions:** Browse and switch past sessions from the sidebar's **Sessions** tab (right-click to rename, fork, or delete), or use `Cmd+K`, `Cmd+F`, or the search icon next to the session title; click the session title to rename it. Ones from the current folder come first in search.
- **Per-session pins:** Each session stores its own pinned `cwd`, `model_provider`, `model_id`, and `thinking_level` in SQLite (restored on switch and honored independently per pane in `2x2` mode).
- **Favorites:** Click `Fav` on any text-bearing block header to star/unstar it into SQLite `favorites`.
- **Save As:** Click `Save As` on any block header (or right-click → **Save As...**) to export via the native macOS save dialog (`.svg` for SVG/charts, `.csv` for tables, `.json` for widgets/JSON, `.patch` for diffs, auto-detected source extensions, or `.md`).
- **Actionable diffs:** `edit` tool calls render as unified/split diff cards; `Reject` reverts the hunk on disk atomically and `Accept` re-applies it.
