<p align="center">
  <img src="docs/logo.png" width="112" alt="fly logo">
</p>

<h1 align="center">fly</h1>

<p align="center"><em>Why Pi, when you can Fly?</em></p>

<p align="center">A minimal, single-binary AI coding agent and graphical workspace written in <strong>pure C23</strong> with <strong>zero runtime dependencies</strong>.</p>

![fly workspace](docs/screenshot.png)

`fly` implements a Pi-style agent core that compiles cleanly with both `clang` and [`ftlc`](https://rysana.com/ftlc), paired with an optional native **Clay + `SDL_GPU` + HarfBuzz/FreeType** GUI built directly into the same executable.

- **Compile-time extensions & pure-C scripting:** C modules listed in [`fly.modules`](fly.modules) compile straight into the binary, with both a **pure-C23 MCP client** (JSON-RPC 2.0 over stdio) and JSONL-over-stdio subprocess tools as runtime escape hatches. `fly script` ships 12 vendored pure-C libraries behind [`include/fly/script.h`](include/fly/script.h).
- **SQLite where we can, TOML for config, JSON where we must:** Sessions (with pinned per-session `cwd`, `model_provider`, `model_id`, and `thinking_level`), full-text search (FTS5), binary image blobs, auth keys, project trust, and favorites live in `~/.fly/fly.db` (WAL mode). Config lives in `~/.fly/config.toml`.
- **Full Indic text shaping:** Weight-matched HarfBuzz + FreeType rendering across English, monospace, and all 9 major Indic scripts (Kannada, Devanagari, Tamil, Telugu, Malayalam, Bengali, Gujarati, Gurmukhi, Odia), including cluster-safe caret movement, wrapping, and IME input.
- **Everything vendored:** Mbed TLS 3.6 LTS, SQLite (+ FTS5), Clay `v0.14`, SDL3 (`SDL_GPU`), FreeType, HarfBuzz, NanoSVG, `stb_image`, `miniz`, plus the pure-C scripting SDK (`yyjson`, `yxml`, `utf8proc`, `mpack`, `Monocypher`, `zstd`, `libyaml`, `PCRE2`, `stb_image_write`/`resize`, `tree-sitter`, `lexbor`) live under `vendor/`.

---

## Values

- **Transparency:** You should be able to see and understand everything that happens inside the app, and inspect it whenever you want — what context is loaded (`AGENTS.md`, skills, memories, context breakdown), which tools and MCP servers are active, why a command ran without asking (`allowed:` labels and `/allow`), what diffs will change, and live debug logs.
- **First-class multilingual support:** Full HarfBuzz + FreeType text shaping, weight-matched fallbacks, cluster-safe editing, and IME input across English and all 9 major Indic scripts — not an afterthought.
- **Self-contained and local-first:** Single binary, zero runtime dependencies, everything vendored, offline embedded docs, and all user state in `~/.fly/` (SQLite + TOML).
- **Speed:** Pure C23 and `SDL_GPU` rendering with windowed layout, so startup, typing, scrolling, and long sessions stay instant.
- **Familiarity:** Feels as quick and direct as a terminal (`!command`, `Ctrl+R` history, `Ctrl+C`, `Ctrl+L`, readline/macOS editing) while keeping the best parts of a native GUI (actionable diffs, charts, tables, and rich text).

---

## Features

### Graphical Workspace (`build/fly-gui` / `build/fly.app`)
- **Rich block stream & themes:** Markdown (`**bold**`, `*italic*`, `` `code` ``, `~~strike~~`, `[link](url)`, tables, task lists), collapsible thinking/tool cards, inline SVG (NanoSVG, with **Raw SVG** / **Rendered** toggle), drag-and-drop raster images (`stb_image` → SQLite `blobs`), dual vibes (`crisp` Linear/Raycast vs `warm` Claude/Craft) × dark/light themes, and **9 high-contrast syntax highlighting themes** + `auto`.
- **Interactive visuals:** Declarative `fly-ui` widgets, interactive cycle-safe DAG graphs, sortable tables, and native charts (`bar`, `line`, `scatter`, `sparkline`, `flamegraph`) parsed from ```` ```fly-chart ```` or `render_chart` (tables convert directly via **As Chart**).
- **2×2 Parallel Split Workspace:** Run up to 4 independent sessions simultaneously with real parallel `pthread_t` workers (`/split`, `Cmd+1`–`4` switch panes, `Cmd+Shift+Enter` maximize/restore active pane). Each session pins its own `cwd`, `model_provider`, `model_id`, and `thinking_level` in SQLite.
- **Multi-provider profiles & live model pickers:** Manage named `[providers.<name>]` profiles (with per-profile `aux_model` and SQLite auth keys) and Quick Presets (`OpenAI`, `OpenRouter`, `Ollama`, `LM Studio`, `Gemini`) inside `/config`. Both `/config` (**Model ID** & **Aux Model**, with `Up`/`Down`/`Enter` keyboard selection) and the bottom status bar model pill (`/models`) fetch and filter live `/v1/models` responses asynchronously.
- **Workspace Git panel & actionable diffs:** Live `edit` tool calls render as unified/split diff cards with atomic hunk **Accept** / **Reject**. The `Changes` drawer adds `Unstaged`/`Staged` tabs, untracked files, async **Stage / Unstage / Stage All**, per-hunk **Revert**, and **Commit**, auto-refreshing after `edit`/`write`/`bash`.
- **Bottom status bar & navigation:** Top bar with `Changes`, `Split` and an overflow menu, plus a pinned footer (folder and git branch on the left; model picker, tool mode, thinking level, context/cost, and live streaming `tok/s` on the right). Includes **Find-in-Session** (`Cmd+Shift+F` / `/find`), clickable `/tree` branch DAG, `/stats` model bar chart + 14-day sparkline + optional `daily_budget_usd` warning, first-run setup and a five-step `/tour` (ask, approve, review, rewind, commit), rich Markdown `/help`, a session outline (prompts with their changed files and errors, `Cmd+B`), and natural macOS scrolling.
- **Streaming controls:** Non-destructive tree-branch **Edit** & **Regen** (forks strictly before the turn in SQLite, with a dismissible branch-edit chip), follow-up prompt **Queue** (auto-queues per busy pane in `2x2` mode), mid-run steering, and live elapsed / `tok/s` readout.
- **Favorites, `Save As`, and `/export`:** Star any block into SQLite `favorites` (`/favorites`), save individual blocks via native macOS `Save As` (`.svg`, `.csv`, `.json`, `.patch`, detected source extensions, `.md`), or export full sessions as `markdown`, `html` (embedded SVG charts), `json`, or `docx` (OOXML via vendored `miniz` with full Indic UTF-8).
- **Terminal feel:** `!command` runs a shell command with live output, `Ctrl+C` stops, `Ctrl+R` searches saved history, `!` lines suggest commands from your own history (`/history import` adds your shell's), and long sessions stay fast because only the visible part is laid out.
- **Editor-grade input:** Monospace prompt box with proportional Indic fallback, clickable URLs & local filepaths, draggable scrollbars, drag-to-select across stream blocks, slash command autocomplete (`/`), `@file` fuzzy mentions, Command Palette (`Cmd+K`), and macOS/readline editing shortcuts.

### Headless Core & Tools
- **Providers:** `anthropic` (Messages API), `openai-completions` (Chat Completions + OpenRouter / LM Studio / Ollama / Gemini / compatible servers), `openai-responses`.
- **Built-in tools:** `read`, `bash`, `edit`, `write`, `glob`, `grep` (PCRE2 `regex: true` in `clang` builds), `ls`, `web_search` (`duckduckgo` zero-key fallback, `brave`, `tavily`, `exa`, `searxng`, `custom`), `web_fetch` (`direct` Mbed TLS + `lexbor` HTML5 parser, `jina`, `firecrawl`, `custom`), and `fly_docs` (offline FTS5 search over embedded app docs).
- **Pure-C23 MCP client:** Connects `[mcp]` stdio JSON-RPC 2.0 servers (tools, resources, prompts, `/mcp reload`, editable in `/config`, gated by SQLite `project_trust`).
- **GUI-only tools:** `render_widget` and `render_chart`.
- **Embedded offline docs:** `docs/commands.md`, `docs/config.md`, `SPEC.md`, `GUI_SPEC.md`, `bench/README.md`, and `include/fly/api.h` are compiled into the binary as hex byte arrays and indexed with an in-memory SQLite FTS5 index.
- **Output modes:** `--mode gui` (default for GUI build), `--print` (`-p`), `--mode json` (JSONL event stream), and `--mode rpc`.

---

## Build

### Prerequisites

- macOS (Xcode Command Line Tools / `clang`) or Linux (`clang`, `make`; plus `cmake`, `pkg-config`, and X11/Wayland/EGL dev headers for `fly-gui`)
- [`ftlc`](https://rysana.com/ftlc) is used automatically for the headless build when it is on `PATH`

### Headless CLI
```sh
make build-only           # ftlc → build/ftlc/fly when available; otherwise clang → build/fly
FLY_CC=clang make build-only
```

### GUI Binary & macOS App Bundle
```sh
make gui                  # outputs build/fly-gui
make app                  # outputs build/fly.app (with procedural dragonfly icon)
```

GitHub Actions (`.github/workflows/build.yml`) builds `fly` + `fly-gui` on Linux x64 and `fly.app` on macOS when a tag is pushed, and uploads those artifacts.

### Nix
```sh
nix build                 # headless fly (uses ftlc when a release binary exists)
nix profile install       # install fly onto PATH
nix run                   # run headless fly
nix build .#fly-gui       # GUI binary + bundled fonts (clang)
nix build .#ftlc          # packaged FTLC 0.5.5 compiler
nix develop               # clang/cmake/make/ftlc shell
```

### Linux GUI via `sbuild` / Rootless `unshare` (Debian)
To build `build/fly-gui` without installing X11/Wayland dev packages on the host, use an `sbuild` unshare tarball (e.g. `~/.cache/sbuild/unstable-amd64-sbuild.tar`):
```sh
mkdir -p /tmp/fly-chroot
unshare --map-root-user --map-auto --mount --pid --fork sh -c '
  tar -xf "$HOME/.cache/sbuild/unstable-amd64-sbuild.tar" -C /tmp/fly-chroot
  rm -f /tmp/fly-chroot/etc/resolv.conf && cp /etc/resolv.conf /tmp/fly-chroot/etc/resolv.conf
  mount -t proc proc /tmp/fly-chroot/proc
  touch /tmp/fly-chroot/dev/null /tmp/fly-chroot/dev/zero /tmp/fly-chroot/dev/urandom
  mount --bind /dev/null /tmp/fly-chroot/dev/null
  mount --bind /dev/zero /tmp/fly-chroot/dev/zero
  mount --bind /dev/urandom /tmp/fly-chroot/dev/urandom
  mkdir -p /tmp/fly-chroot/build/fly && mount --bind "$PWD" /tmp/fly-chroot/build/fly
  /usr/sbin/chroot /tmp/fly-chroot env DEBIAN_FRONTEND=noninteractive PATH=/usr/sbin:/usr/bin:/sbin:/bin sh -c "
    apt-get update && apt-get install -y --no-install-recommends \
      clang cmake make pkg-config libx11-dev libxext-dev libxrandr-dev libxcursor-dev \
      libxi-dev libxfixes-dev libxinerama-dev libxss-dev libxtst-dev \
      libwayland-dev libxkbcommon-dev libegl-dev libgl-dev libdrm-dev libgbm-dev &&
    cd /build/fly && make -j\$(nproc) gui
  "
'
rm -rf /tmp/fly-chroot
```

---

## Quick Start

### Launch the GUI
```sh
open build/fly.app
# or
./build/fly-gui
```

Open `/config` inside the app (or press `Cmd+K` → Settings) to pick a provider, model, base URL, and save API keys to `~/.fly/config.toml` and SQLite `auth`.

### CLI Examples
```sh
# One-shot prompt
./build/fly -p "Explain epoll vs kqueue"

# JSONL event stream
./build/fly --mode json "List C files in src/"

# Search session history (SQLite FTS5)
./build/fly search "HarfBuzz"

# Search embedded docs offline
./build/fly --docs
./build/fly --docs search "web_search brave"

# Export a session (JSONL in headless CLI; md/html/json/docx in fly-gui)
./build/fly export <session-id> > session.jsonl
./build/fly-gui export <session-id> --format docx --out session.docx

# Inspect compiled modules and embedded build recipe
./build/fly --list-modules
./build/fly --build-info

# Run the example fly/script.h programs (see examples/README.md)
./build/fly script examples/json_keys.c
./build/fly script examples/csv_cols.c
./build/fly script examples/toml_get.c
./build/fly script examples/c_funcs.c
./build/fly script examples/html_ps.c
```

See [`docs/commands.md`](docs/commands.md) for the complete list of CLI flags, GUI slash commands, and keyboard shortcuts.

---

## Configuration

All user state lives under `~/.fly/`:
- `~/.fly/config.toml` — provider, model, `base_url`, `thinking_level`, `[web.search]`, `[web.fetch]`, and `[stdio_tools]`
- `~/.fly/fly.db` — SQLite database (`sessions`, `entries`, `entries_fts`, `blobs`, `project_trust`, `auth`, `favorites`)
- `~/.fly/last_export_dir` — remembered default folder for `/export`

See [`docs/config.md`](docs/config.md) for a full example `config.toml` and API key resolution order.

---

## Extending `fly`

### 1. Compile-time C Modules (Primary)
Register a module in [`fly.modules`](fly.modules):
```text
# <c_symbol> <relative_source_path>
example_hello ext/example_hello.c
```
Then rebuild with `make build-only` (or `fly rebuild`), which runs `tools/gen_manifest.c` to regenerate the build list and embed the build recipe/manifest hash into the binary. See [`include/fly/api.h`](include/fly/api.h) and [`SPEC.md`](SPEC.md).

### 2. Runtime Escape Hatch (JSONL over stdio)
Configure out-of-process tool servers in `~/.fly/config.toml`:
```toml
[stdio_tools]
commands = ["/path/to/my-tool-server"]
```

---

## Testing & Benchmarks

```sh
make test                         # M0–M5 core & integration suite
make test-m3                      # SQLite + core file/shell tools
python3 tests/test_web.py build/fly
python3 tests/test_mcp.py build/fly
make script-test                  # Verify all 12 bundled pure-C script libs
make gui-test                     # Builds build/fly-gui and runs --gui-self-test
make gui-bench                    # Shaping, layout, tokenizer & DAG benchmarks
make bench                        # Core benchmarks (see bench/README.md)
make san                          # ASan + UBSan
make tsan                         # TSan
```

> **Note:** `tests/test_m4.py` uses the configured default provider when `--provider` is omitted; pass `--provider anthropic` if your `~/.fly/config.toml` defaults to another provider.

---

## Repository Layout

| Path | Description |
| --- | --- |
| `include/fly/` | Public C23 headers (`api.h`, `store.h`, `tools.h`, `docs.h`, `runtime.h`, etc.) |
| `src/base/` | Arena allocator, strings, maps, JSON, schema, TOML, cancellation, IDs |
| `src/ai/` | Types, HTTP client, SSE parser, auth resolver, Mbed TLS wrapper |
| `src/agent/` | Agent loop, message queues, parallel tool execution |
| `src/session/` | Prompt builder, compaction, SQLite WAL + FTS5 store (`store_sqlite.c`) |
| `src/modes/` | `runtime.c`, `print.c`, `json.c`, `rpc.c`, `event_json.c` |
| `src/modules/` | Built-in tools, LLM providers, and `stdio_tools` extension host |
| `src/gui/` | Clay + `SDL_GPU` + HarfBuzz/FreeType UI (`gui_main.c`, `gui_internal.h`, `gui_drawer.c`, `gui_overlays.c`, `gui_bench.c`, `gui_git.c`, `gui_usage.c`, `gui_find.c`, `gui_tour.c`, charts, widgets, diffs, syntax themes, SVG/images, `.docx`/HTML/MD/JSON export) |
| `src/script/` | Pure-C scripting SDK glue (`libfly_script.a`, `include/fly/script.h`) |
| `src/core/` | CLI, docs index, module registry, extension API host, self-rebuild |
| `tools/` | Pure-C23 build generators (`gen_manifest.c`, `gen_docs.c`) |
| `vendor/` | Mbed TLS, SQLite, Clay, SDL3, FreeType, HarfBuzz, NanoSVG, `stb`, `miniz`, `yyjson`, `yxml`, `utf8proc`, `mpack`, `Monocypher`, `zstd`, `libyaml`, `PCRE2`, `tree-sitter`, `lexbor` |
| `docs/` | [`commands.md`](docs/commands.md), [`config.md`](docs/config.md), [`design.md`](docs/design.md), [`remote.md`](docs/remote.md) |
| `tests/` | Unit & end-to-end test suite (`test_m0.sh`–`test_m5.py`, `test_web.py`, `test_mcp.py`, `test_script_libs.c`) |
| `bench/` | Benchmarks comparing `fly` against Pi ([`bench/README.md`](bench/README.md)) |

---

## Documentation

- [`docs/commands.md`](docs/commands.md) — CLI flags, slash commands, and keyboard shortcuts
- [`docs/config.md`](docs/config.md) — `config.toml`, storage layout, built-in tools, and API key resolution
- [`docs/design.md`](docs/design.md) — agent harness design, including FreeHand ideas considered and implemented
- [`SPEC.md`](SPEC.md) — Headless C23 core specification & compile-time module architecture *(historical design doc)*
- [`GUI_SPEC.md`](GUI_SPEC.md) — Clay + `SDL_GPU` + HarfBuzz/FreeType GUI specification *(historical design doc)*
- [`AGENTS.md`](AGENTS.md) — Developer guide & critical gotchas for coding sessions
- [`bench/README.md`](bench/README.md) — Benchmark methodology and usage

---

## License

MIT — see [`LICENSE`](LICENSE).
