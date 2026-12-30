# fly Configuration & Storage

All persistent user data lives under `~/.fly/`:

- `~/.fly/config.toml` — default provider/model, named `[providers.<name>]` profiles, `[remotes.<name>]` SSH servers, `aux_*`, `theme`, `style`, `syntax_theme`, `daily_budget_usd`, `tool_mode`/`tool_allow`/`tool_deny`, `[guardrails]`, `[lsp]`, `[mcp]`, `[web.search]`, `[web.fetch]`, and optional `[stdio_tools]`
- `~/.fly/fly.db` — SQLite database (WAL + FTS5) storing `sessions` (with pinned per-session `cwd`, `model_provider`, `model_id`, and `thinking_level`), `workspaces`, `entries`, `entries_fts`, `blobs`, `project_trust`, `auth`, `favorites`, `plan_items`, `memories`, `memories_fts`, `checkpoints` (shadow-git tree SHAs per user turn), `trace_turns` / `trace_events` (30-day rolling retention), and `history` (what you typed at the input line, with secrets filtered out)
- `~/.fly/last_export_dir` — remembered folder for `/export` (defaults to launch directory, then `$HOME`)
- `~/.fly/tour_loop` — finished tour steps
- `~/.fly/last_cwd` — remembered workspace folder when `fly.app` is launched from Finder (`cwd = "/"`)
- `~/.fly/pane_sizes.toml` — remembered GUI pane/divider sizes
- `~/.fly/backups/<time>/` — database and `config.toml` copies made by the Control tab's **Backup** button

## Example `~/.fly/config.toml`

```toml
default_provider = "anthropic"          # anthropic | openai-completions | openai-responses
default_model    = "claude-sonnet-4-5"
base_url         = ""                   # e.g. http://127.0.0.1:1235/v1 for LM Studio
thinking_level   = "medium"             # off | minimal | low | medium | high | xhigh | max
theme            = "system"             # system | dark | light
style            = "crisp"              # crisp (Linear/Raycast) | warm (Claude/Craft editorial)
syntax_theme     = "auto"               # auto | tokyo-night | github-dark | dracula | gruvbox-dark | catppuccin-mocha | github-light | solarized-light | catppuccin-latte | gruvbox-light
reduced_motion   = false                # disable pulsing animations
zoom             = 1.0                  # text size, 0.7 to 2.5 (saved by Cmd+= / Cmd+-)
daily_budget_usd = 0.0                  # warn in /stats when today's estimated cost passes this (>0 enables)
tool_mode        = "auto"               # auto | ask | readonly (saved by /mode and the footer; see below)
tool_allow       = ""                   # optional CSV: a tool ("mcp__github__*"), "bash:make test" or "write:docs/"
sandbox_allowed  = true                 # macOS: limit commands that run without asking in ask and readonly mode (see below)
sandbox_auto     = false                # macOS: the same limits for every bash command in auto mode
short_output     = true                 # shorten long command output before the model reads it (saved by /short-output)
prompt_cache     = true                 # Claude only: reuse the earlier conversation at a lower price (writing the cache costs 1.25x input; restart to apply)
xray             = "meta"               # meta | full (opt-in redacted wire JSON capture for /xray; metadata spans are always on in memory)
tool_deny        = ""                   # optional CSV globs always blocked (e.g. "bash:rm -rf")
# Optional fast/cheap auxiliary model for auto session titling & /compact
# aux_provider   = "openai-completions"
# aux_model      = "gpt-4o-mini"
# aux_base_url   = ""

# Optional named provider profiles (add/switch/delete in /config or /provider <name>; keys live in SQLite auth)
# active_profile = "openrouter"
# [providers.openrouter]
# api       = "openai-completions"
# base_url  = "https://openrouter.ai/api/v1"
# model     = "openai/gpt-4o-mini"
# aux_model = "openai/gpt-4o-mini"   # optional per-profile fast model for auto-title & /compact
#
# [providers.ollama]
# api      = "openai-completions"
# base_url = "http://127.0.0.1:11434/v1"
# model    = "llama3.2"

# Optional MCP servers (JSON-RPC 2.0 over stdio; prefix optional "alias=command", editable in /config)
# [mcp]
# commands = ["demo=python3 my_mcp_server.py"]

# Optional LSP servers (JSON-RPC 2.0 Content-Length over stdio; prefix "lang=command")
# [lsp]
# commands = ["c=clangd", "py=pyright-langserver --stdio"]

# Configurable guardrails (destructive bash block, protected write/edit paths, secret redaction)
# [guardrails]
# enabled         = true
# redact_secrets  = true                # hide secrets in saved sessions, and ask before sending one
# deny_bash       = ["rm -rf /", "mkfs.", "dd if=", "chmod -R 777 /"]
# protected_paths = [".env", ".ssh/", "id_rsa", "id_ed25519", ".aws/credentials", ".netrc"]

# Input history (Ctrl+R). Secrets are filtered out before anything is written, and that part has no off switch.
# [history]
# save = true                           # false = keep typed lines in memory only

# Optional post-edit verification stop-hook (runs after any turn calling edit/write)
# [verify]
# enabled  = true
# cmd      = "make test-m3"
# auto_fix = false                      # when true, runs one bounded fix turn on failure

# Optional web search backend (used by built-in web_search tool)
[web.search]
provider      = "brave"                 # brave | tavily | exa | searxng | duckduckgo | custom
url           = ""                      # required for searxng or custom
method        = "GET"                   # GET | POST (for custom)
auth_header   = "Authorization"
auth_prefix   = "Bearer "
api_key_env   = "MY_SEARCH_KEY"
body_template = "{\"q\":\"{{query}}\",\"limit\":{{max_results}}}"

# Optional web fetch backend (used by built-in web_fetch tool)
[web.fetch]
provider    = "direct"                  # direct | jina | firecrawl | custom
url         = ""                        # required for custom (supports {{url}})
auth_header = "Authorization"
auth_prefix = "Bearer "
api_key_env = "MY_FETCH_KEY"

# Optional runtime escape-hatch subprocess tools (JSONL over stdio)
[stdio_tools]
commands = []

# Optional SSH remote fly servers (see docs/remote.md)
# [remotes.devbox]
# host        = "user@host"
# port        = "22"
# fly_bin     = "fly"
# default_cwd = "/home/user/project"
```

## Tool Approval Mode

- `auto` — tools run without asking.
- `ask` — the GUI asks before `bash`, `script`, `write`, `edit`, and every MCP or extension tool. `--print`, `--mode json` and `--mode rpc` cannot ask, so they block what would have asked.
- `readonly` — `bash`, `script`, `write` and `edit` are blocked unless `tool_allow` matches. MCP and extension tools still run.

### What runs without asking in `ask` mode

1. **Commands that only read:** `ls`, `cat`, `head`, `tail`, `wc`, `rg`, `grep`, `find`, `sort`, `sed -n 10,20p`, `git status`, `git diff`, `git log` and similar. Options that write a file or start a program (`find -exec`, `sort -o`, `git diff --output`) still ask.
2. **What you allowed:** In the approval box, choose this exact command, anything starting with its first words (`make test`), or an MCP tool, for this project or only this session. The rule is saved in `~/.fly/fly.db`, never in the project, and counts only in the folder where the command runs. `/allow` lists and removes rules.
3. **`tool_allow`:** a comma-separated list. `web_*` matches tool names, `bash:make test` matches commands starting with those words in any folder, and `write:docs/` or `edit:docs/` matches paths starting with that text.

Every part of a command joined with `&&`, `||`, `;` or `|` must be allowed. Variables, `$(...)`, backticks, background jobs and redirects to files always ask, unless you allowed that exact command. `sudo`, `rm`, `git push`, `curl`, installers, and shells or interpreters such as `python` can only be allowed as an exact command. Commands containing a secret cannot be saved.

A rule trusts whatever the command does: allowing `make test` allows anything the `Makefile` runs, including after the agent edits it. `tool_deny` and `[guardrails]` are checked first and always win.

### The sandbox for commands that run unasked (macOS)

A `bash` command that runs without asking in `ask` or `readonly` mode is confined with `sandbox-exec`. Set `sandbox_auto = true` to do the same for every `bash` command in `auto` mode. Confined commands show `allowed in sandbox:` and the reason.

- **Can write to:** the project (its git repository, or the workspace folder), temp folders, and the caches in `~/Library/Caches`, `~/.cache`, `~/.npm`, `~/.cargo/registry`, `~/.cargo/git` and `~/go/pkg`. If the workspace is your home folder or above it, only the temp folders and caches.
- **Cannot write to:** the project's `.git/hooks` and `.git/config`.
- **Cannot read or write:** `~/.fly`, `~/.ssh` (except `config` and `known_hosts`), `~/.aws`, `~/.gnupg`, `~/.config/gh` and `~/.netrc`.
- **Cannot:** open apps, send Apple events, or use `launchctl`.

Network access and reading other files stay open, so this limits damage but does not stop a command from sending your code somewhere. Commands you approve one at a time and `!` commands are not confined, and neither is `auto` mode unless you turn it on. Tools that start their own sandbox (such as `swift build`) fail inside it. Set `sandbox_allowed = false` to turn it off.

When the sandbox blocks something and the command fails, the GUI asks whether to run it again without the sandbox. It then starts over from the beginning, so anything it already did happens twice. `--print`, `--mode json` and `--mode rpc` cannot ask, so the command stays failed.

## Short Output

The model reads a shorter version of what these commands print, when run on their own (`cd folder &&` in front is fine):

- `git diff`, `git show`: one line of context around each change instead of three. Changes in lock files and minified files are cut after about 40 lines.
- `git log`: one line per commit and the first three lines of its message, subject included. `git status`: no hints.
- `make`, `ninja`, `cmake --build`, `ctest`, `cargo`, `go`, `npm`/`pnpm`/`yarn` builds and tests, `pytest`, `pip install`: compiler commands, progress and passed tests are counted instead of listed. Errors and anything unknown stay.

Lines over 500 bytes are cut. Output under 1 KB, piped commands, and your own `!` commands are never shortened.

The tool row shows the size before and after, and **Show full output** shows the original (up to 2,000 lines or 256 KB). The model can read all of it with `read` and the path `output:<id>`. fly saves it first, with known secret formats masked, in `~/.fly/fly.db`: the newest 300 outputs, up to 30 days and 4 MB each. Deleting a session does not delete them earlier. Output over the 50 KB or 2,000 line limit is saved the same way, for any command. `/stats` shows how much was saved.

`/short-output off` turns this off from the next command on, in every pane, and saves `short_output = false`. Without the GUI, set that yourself. You can also add filters for other commands. Yours win over the built-in ones:

```toml
[output_filters.terraform]
match     = "terraform plan"            # the words the command starts with
drop      = ["Refreshing state", "^$"]  # hide lines matching any of these (PCRE2 regular expressions; POSIX ERE in builds without the script SDK)
# keep    = ["^Plan:", "^  # "]         # or show only lines matching one of these
max_lines = 100                         # then only the last 100
```

## Built-in Tools

- `read`, `bash`, `edit`, `write` — core local coding tools. `bash` runs `/bin/sh -c` and accepts `timeout` in seconds (default 120); the process group is killed when it expires
- `script` — compile and run a C program (`source` or `path`, optional `args`, `timeout` default 120). May include `fly/script.h`. Returns JSON (`ok`, `exit`, `json` or `stdout`); output is capped like `bash` and saved as `output:<id>` when truncated. Asks in `ask` mode and is blocked in `readonly` unless `tool_allow` matches
- `web_search` — pluggable search (`brave`, `tavily`, `exa`, `searxng`, `custom`, or zero-key `duckduckgo` fallback)
- `web_fetch` — direct Mbed TLS fetch with HTML-to-text stripping, or `jina` / `firecrawl` / `custom`
- `fly_docs` — searches and reads the documentation embedded directly inside the `fly` binary (`list` | `search` | `read`)
- `plan` — persists a structured per-session task checklist in SQLite (`set` | `list` | `clear`) and injects active items into the system prompt
- `memory` — persists cross-session project/global memories in SQLite with FTS5 search (`remember` | `recall` | `list` | `forget`) and injects top entries into the system prompt
- `subagent` — spawns an isolated child `fly` runtime (`readonly`, `provider`, `model`, `cwd`, linked via `parent_session_id`, depth capped `< 2`) returning a compact summary
- `repo_map` — generates a compact `tree-sitter` symbol outline (C/Python/JS) of a directory/workspace
- `lsp_diagnostics`, `lsp_definition`, `lsp_references` — exposed automatically when `[lsp] commands` servers are connected (and post-`edit`/`write` diagnostics are appended automatically to tool results)
- `render_widget` (GUI only) — renders safe declarative `fly-ui` interactive widgets inline
- `render_chart` (GUI only) — renders native GPU charts (`bar`, `line`, `scatter`, `sparkline`, `flamegraph`) inline with HarfBuzz/Indic labels and hover tooltips (also parsed from ```` ```fly-chart ```` fences and exported as vector SVG in `/export html`)

## API Key Resolution

For LLM providers, keys resolve in order:
1. `--api-key` CLI override
2. SQLite `auth` table keyed by active profile name (editable from `/config` in the GUI)
3. Provider environment variable (`ANTHROPIC_API_KEY`, `OPENAI_API_KEY`, etc.)

For `web_search` / `web_fetch`, keys resolve in order:
1. Inline TOML `api_key`
2. Configured `api_key_env` or provider default (`BRAVE_API_KEY`, `TAVILY_API_KEY`, `EXA_API_KEY`, `JINA_API_KEY`, `FIRECRAWL_API_KEY`)
3. SQLite `auth` table (`brave`, `tavily`, `exa`, `jina`, `firecrawl`, `web_search`, `web_fetch`)

## Input history and secrets

Each line you send is saved in the `history` table with its time, folder, session and kind (`prompt`, `shell` or `slash`). Shell commands also get `ok` and `duration_ms`. Command output is not saved there.

`/history import` adds commands from your zsh or bash history, only when you ask. They pass through the same filter first. Shell history does not record the folder or whether a command worked, so imported commands count for less than ones run in fly. Your shell's own file is not changed. Suggestions for `!` lines come from this table, on this computer, without a model.

Before a line is written, these are replaced with `[redacted]`:

- API keys saved in fly, and environment variables whose names end in `KEY`, `TOKEN`, `SECRET`, `PASSWORD` or `PASSWD`
- known key formats (OpenAI, Anthropic, GitHub, GitLab, AWS, Google, Slack, Stripe, Hugging Face, npm, JWT and others)
- named values such as `password=...`, `"api_key": "..."`, `--token ...` and `the password is ...`
- `Bearer` / `Basic` headers, `curl -u user:pass`, logins inside URLs, and private key blocks
- long random-looking strings with mixed case and digits

It cannot recognize a secret that looks like ordinary text and has no name next to it. Start a line with a space to keep it out of saved history, or use `/history clear` to erase everything.

Saved sessions use the same filter for your prompts, `/compact` summaries and generated titles. A resumed session therefore shows the model `[redacted]` instead of the secret. Model replies, tool calls and tool output use a lighter filter that only knows key formats, because hiding too much there would damage code the model needs to see again.

The filter changes only what is stored. If a prompt seems to contain a secret, the GUI asks before sending it, and plain `Enter` does not confirm. `--print`, JSON and RPC modes do not ask. Setting `guardrails.redact_secrets = false` turns off both the session filter and this question; input history is always filtered.
