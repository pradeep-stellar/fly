# AGENTS.md — `fly` Developer Guide

Concise map of `fly` (Pi core in C23 with a single-binary Clay + SDL_GPU + HarfBuzz/FreeType GUI) for future coding sessions.

## Architecture & Key Decisions

- **Pure C23 headless core** (`src/base`, `src/ai`, `src/agent`, `src/session`, `src/modes`, `src/core`, `src/modules`): must compile cleanly with **both** `clang` (`-std=c23 -O2 -Wall -Wextra -Wpedantic -Werror`) and `ftlc` (`FLY_CC=ftlc`).
- **Unified single-binary GUI** (`src/gui/`): built with `clang` against vendored static libs (`libSDL3.a`, `libharfbuzz.a`, `libfreetype.a`, `libmbedtls.a`, `sqlite3.o`). Output: `build/fly-gui` and macOS app bundle `build/fly.app`.
- **Storage policy:** SQLite where we can (`~/.fly/fly.db`, WAL + FTS5), TOML for config (`~/.fly/config.toml`), JSON only where wire/schema format requires it.
  - **`vendor/sqlite/sqlite3.h` stays strictly inside `src/session/store_sqlite.c`.** Never include `sqlite3.h` from other files; expose typed helpers in `include/fly/store.h` (or `include/fly/docs.h` for the in-memory FTS5 doc index).
- **Compile-time extensions:** Modules are registered in `fly.modules` (`<c_symbol> <relative_source_path>`), processed by `tools/gen_manifest.c` into `build/fly_module_sources.list`. Runtime escape hatch: JSONL-over-stdio subprocess tools in `src/modules/ext/stdio_tools.c`.
- **Embedded docs:** Keep docs cross-platform using `tools/gen_docs.c` → `build/fly_docs_gen.h` (raw hex byte arrays, chunked on `#`/`##` headings outside code fences — avoids C23 `#embed` / linker blob portability issues and works with `ftlc`).
  - Docs embedded: `docs/commands.md`, `docs/config.md`, `docs/remote.md`, `docs/design.md`, `SPEC.md`, `GUI_SPEC.md`, `bench/README.md`, `include/fly/api.h` (`DOCS_FILES` in `Makefile`).
  - Update `docs/commands.md` / `docs/config.md` whenever adding slash commands, flags, config keys, or tools.

## Vendored Dependencies (`vendor/`)

- `vendor/mbedtls/` — Mbed TLS 3.6 LTS (lazy CA loading via `rt_ensure_tls()` guarded by `tls_mu`).
- `vendor/sqlite/` — SQLite amalgamation with `-DSQLITE_ENABLE_FTS5 -DSQLITE_THREADSAFE=1`.
- `vendor/clay/` — Clay `v0.14` layout engine.
- `vendor/sdl3/` — SDL3 `3.4.22` static (`SDL_GPU` Metal on macOS, `SDL_ShowOpenFolderDialog`, `SDL_OpenURL`, `SDL_EVENT_DROP_FILE`).
- `vendor/freetype/` — FreeType `2.15.0` static (built with `-DFT_DISABLE_HVF=ON`).
- `vendor/harfbuzz/` — HarfBuzz `15.2.0` single-TU (`harfbuzz.cc` with `hb-ft`).
- `vendor/nanosvg/` — NanoSVG header-only SVG → RGBA8 rasterizer.
- `vendor/stb/` — `stb_image.h` header-only PNG/JPEG/BMP/GIF/TGA decoder.
- `vendor/miniz/` — `miniz` 3.0.2 single-file ZIP/DEFLATE library (used by `gui_docx.c` for `.docx` export).
- `vendor/fonts/` — 12 static Noto Sans TTFs (Regular, Bold, Mono + all 9 Indic scripts, SIL OFL 1.1, `LICENSE-Noto.txt`), bundled into `fly.app/Contents/Resources/fonts/`.
- Pure-C scripting SDK (`build/libfly_script.a`, `include/fly/script.h`, bundled into `fly.app/Contents/Resources/script_sdk/`): `yyjson`, `yxml`, `utf8proc`, `mpack`, `Monocypher`, `zstd`, `libyaml`, `PCRE2` (interpreter mode, no JIT), `stb_image_write`/`stb_image_resize` (`src/script/fly_script_stb.c`), `tree-sitter` (+ C/Py/JS/JSON/TOML grammars), `lexbor`. (`clang` builds define `-DFLY_HAVE_SCRIPT_LIBS=1`; `ftlc` builds fall back to pure-C23.)

## Directory Map

| Path | Responsibility |
| --- | --- |
| `include/fly/` | Public C23 headers (`api.h`, `store.h`, `tools.h`, `docs.h`, `http.h`, `runtime.h`, etc.) |
| `src/modules/tools/` | Built-in tools: `read.c`, `bash.c`, `script.c` (`script`: compile and run C / `fly/script.h`), `edit.c`, `write.c`, `search.c` (`glob`/`grep`/`ls`), `web.c` (`web_search`/`web_fetch`), `docs.c` (`fly_docs`), `compact.c` (shortens command output; the full text is saved as `output:<id>`). `bash.c` and `script.c` confine calls with `ctx->sandbox` set (commands that ran unasked, macOS only) |
| `src/modules/ext/` | `stdio_tools.c` (JSONL-over-stdio), `mcp_client.c` (pure-C23 JSON-RPC 2.0 MCP client) |
| `src/modules/providers/` | `anthropic.c`, `openai_compat.c`, `openai_responses.c` |
| `src/core/allow.c` | Which shell commands may run unasked in `ask` mode: strict parser, read-only list, rule matching, and which "starts with" rule to offer. Anything it does not understand must end in "ask" |
| `src/session/store_sqlite.c` | Only TU including `sqlite3.h`; owns `sessions` (with pinned `cwd`/`workspace_id`/`model_provider`/`model_id`/`thinking_level` + pagination), `workspaces`, `entries` (+ usage aggregation by model & day), `entries_fts`, `blobs`, `project_trust`, `auth`, `favorites`, `prompt_templates`, `history` (input lines, always filtered by `fly_guardrails_redact_line()` inside `fly_store_history_add()` and `_import()`; negative ids = imported from a shell; `_suggest()` ranks completions, next commands and fixes), and lazy `:memory:` `docs_fts` |
| `src/gui/gui_fonts.{h,c}` | Logical fonts (`FLY_FONT_UI`, `FLY_FONT_MONO`, `FLY_FONT_UI_BOLD`) + weight-matched Indic fallbacks (all 9 scripts) |
| `src/gui/gui_text.{h,c}` | Script-run itemizer, HarfBuzz shaping, R8 glyph atlas, Indic-safe cluster stepping, hit-testing, wrapping |
| `src/gui/gui_gpu.{h,c}` | `SDL_GPU` single-pass batcher (`sdf_box`, `vector_aa`, `text_atlas`, `image_quad`) |
| `src/gui/gui_clay.{h,c}` | Clay `v0.14` bridge |
| `src/gui/gui_blocks.{h,c}` | Block stream (`USER`, `PROSE`, `THINKING`, `CODE`, `DIFF`, `TOOL`, `ERROR`, `CHART`, `GRAPH`, `TABLE`, `WIDGET`, `IMAGE`, `SVG`), `file_path`, `fav_id` |
| `src/gui/gui_viz.{h,c}` | Line/Bar/Scatter/Sparkline/Flamegraph, interactive cycle-safe DAG, sortable table |
| `src/gui/gui_widgets.{h,c}` | Safe declarative `fly-ui` JSON → Clay AST widget engine |
| `src/gui/gui_internal.h` | Shared GUI state (`gui_app_t`, `ui_ev_queue_t`, `str_arena_t`, `gui_theme_t`, `focus_target_t`) and cross-TU prototypes. Colors come from `app->th` (set by `gui_theme_for()`); never hardcode them |
| `src/gui/gui_syntax.{h,c}` | Line syntax tokenizer, 9 high-contrast syntax themes + `auto`, side-by-side diff pairing, diff path extraction, atomic hunk apply/revert (`fly_diff_apply_hunk`) |
| `src/gui/gui_git.{h,c}` | Workspace Git snapshot, staging/unstaging, stage-all, commit (invoked via async workers) |
| `src/gui/gui_usage.{h,c}` | Local fallback pricing, `/stats` model usage bar chart, 14-day sparkline, `/tree` session DAG (`fly_graph_node_t.id[64]`) |
| `src/gui/gui_find.{h,c}` | Pure-C23 Find-in-Session (`Cmd+Shift+F` / `/find`) scanner and navigation state |
| `src/gui/gui_tour.{h,c}` | 5-step Tour (`FLY_TOUR_ASK/APPROVE/REVIEW/REWIND/COMMIT`) & progress (`~/.fly/tour_loop`); `tour_mark()` ticks a step only when the real action happens |
| `src/gui/gui_drawer.c` | Right drawer panels (`Pinned`, `Tour`, full `Changes` Git panel) |
| `src/gui/gui_overlays.c` | Floating overlays (`FindBar`, `Export`, `Config` with inline model pickers, `Models`, `Palette`, `Approval`, `Rename`, context menus) |
| `src/gui/gui_bench.c` | `fly_gui_write_icon_ppm()`, `fly_gui_export_session()`, `fly_gui_bench()` |
| `src/gui/gui_md.{h,c}` | Rich Markdown block + inline parser (`**bold**`, `*italic*`, `` `code` ``, `[link](url)`, `~~strike~~`, tables, tasks) |
| `src/gui/gui_svg.{h,c}` | NanoSVG rasterizer |
| `src/gui/gui_img.{h,c}` | `stb_image` raster decoder + format checks |
| `src/gui/gui_export.{h,c}` | `/export` renderer (`markdown`, `html`, `json`, `docx`), default dir resolution (`~/.fly/last_export_dir` → `launch_cwd` → `$HOME`) |
| `src/gui/gui_docx.{h,c}` | Pure-C OOXML `.docx` exporter via vendored `miniz` |
| `src/gui/gui_links.{h,c}` | Clickable URL & existing filepath scanner (`stat()`-verified, `:line[:col]` stripped, `SDL_OpenURL`) |
| `src/gui/gui_icon.{h,c}` | Procedural SDF colorful dragonfly app icon (feeds `SDL_SetWindowIcon` and `.icns`) |
| `src/gui/gui_main.c` | Workspace UI, session outline sidebar (`emit_outline()`, rows on screen only; sessions live in the palette), plus a `Control` tab (`emit_control()`/`control_rebuild()` cached snapshot of tools, AGENTS.md files, MCP, skills, defaults, project trust/pins and allow counts; actions reuse slash commands), `TopBar` + pinned `32px` `FooterBar`, `ComposerBox` (`FLY_FONT_MONO`, `16px`), macOS/readline editing, async workers (`models`, `changes`, `git_op`, `qworkers[4]`), `Save As`, drag selection, drag-and-drop |
| `tools/` | `gen_manifest.c`, `gen_docs.c` (pure-C23 build-time generators) |
| `tests/` | `test_m0.sh`, `test_m1.c`–`test_m3.c`, `test_m4.py`, `test_m5.py`, `test_web.py`, `test_mcp.py`, `test_script_libs.c` |

## Build & Verify Commands

```sh
# Headless core (clang) + tests
make build-only           # uses ftlc when on PATH, else clang
make test                 # M0–M5
make test-m3              # SQLite + core tools (does NOT link http.c/web.c/docs.c)
python3 tests/test_web.py build/fly

# Headless core (FTLC single-process whole-program build)
FLY_CC=ftlc make build-only   # or just `make build-only` when ftlc is on PATH
./build/ftlc/fly --docs search favorites

# GUI + self-tests + macOS .app bundle
make gui-test             # builds build/fly-gui and runs --gui-self-test
make app                  # builds build/fly.app with dragonfly fly.icns
make gui-bench            # shaping/layout/tokenizer/DAG benchmarks

# Sanitizers
make san                  # ASan + UBSan
make tsan                 # TSan
```

**Fast checks after changes:**
- Shared core / `store_sqlite.c` / `tools/` touched → run `make test-m3`, `make build-only`, `FLY_CC=ftlc make build-only`, `make gui-test && make app`.
- `src/gui/` only touched → `make gui-test && make app`.
- `src/modules/tools/web.c` touched → also run `python3 tests/test_web.py build/fly`.
- Inspect `build/fly_icon_512.png` visually if modifying `src/gui/gui_icon.c`.

## Critical Gotchas

- **Stream layout is windowed:** `build_ui()` lays out only blocks near the viewport; the rest are spacers sized from `blk->lay_h`. A block off screen has no Clay element, so never expect `Clay_GetElementData()` to find it. Use `scroll_to_block_id` to reach one, and `layout_frame()` (not bare `build_ui()`) for a settled frame. `make gui-bench` prints `ui_frame` for 10/100/1000 turns; the three must stay close.
- **Mouse coordinates and `win_w`/`win_h`/`dpi` already include `app->zoom`** (scaled once at the top of the event loop).
- **`ftlc` limitations:** Cannot compile Objective-C `.m`, C++, or link prebuilt `.o`/`.a`/Apple frameworks. Keep headless core pure C23; `Makefile` compiles all core + module + mbedtls + sqlite sources together in one `ftlc` invocation.
- **Clay `v0.14`:**
  - Use `CLAY({ .id = CLAY_ID("..."), ... })` syntax (not v0.13 2-arg form).
  - Unclipped `GROW(0)` parents let tall scroll children push `ComposerRow` off-screen — always pin `Root`/`Body`/`MainPane`/`Stream` heights explicitly with `.clip = { .vertical = true }`.
  - Pass `enableDragScrolling = false` to `Clay_UpdateScrollContainers()` so drag-to-select and draggable scrollbars do not conflict.
  - Anchor popups above `ComposerBox` with `.attachTo = CLAY_ATTACH_TO_ELEMENT_WITH_ID`, `.parentId = CLAY_ID("ComposerBox").id`.
  - **`Clay_UpdateScrollContainers()` multiplies `scrollDelta` by `10.0f` internally** — keep `ev.wheel.{x,y}` gain small (~`1.6f`, clamped to `±12.0f`) so macOS trackpad scrolling stays natural.
  - `Clay_GetElementData()` retains stale bounds for closed floating overlays — always gate overlay shadows on their actual open booleans.
- **HarfBuzz + FreeType + Indic:**
  - Call `hb_font_set_scale(hb_font, x_ppem*64, y_ppem*64)` alongside `hb_ft_font_changed()` on resize (`hb_ft_font_create_referenced()` freezes scale otherwise).
  - macOS `.ttc` index `0` is not always Regular (`NotoSansKannada.ttc#0` is Thin 100; `KohinoorGujarati.ttc#0` is Bold 700). `gui_fonts.c` selects Regular by probing `OS/2` `usWeightClass`.
  - Color emoji: FreeType has no PNG support here, so `gui_gpu.c` gets each PNG from HarfBuzz (`hb_ot_color_glyph_reference_png`) and draws it as an image. Never send `emoji_face` glyphs to the R8 atlas for drawing. New fallback faces go after the script faces and before emoji.
 - `ComposerBox` uses `FLY_FONT_MONO` (`14px`) with proportional Indic HarfBuzz fallbacks; keep `draw_caret_overlay()`, `move_caret_vertical()`, `build_ui()`, and IME anchor using the same font ID/size.
- **macOS Finder launch cwd:** Double-clicking `fly.app` launches with `cwd = "/"`. Guard against `"/"` when defaulting user directories (see `fly_export_resolve_dir()`).
- **SDL3 callbacks:** `SDL_ShowOpenFolderDialog` and `SDL_ShowSaveFileDialog` may invoke callbacks off the main thread — always push results through `ui_ev_queue_t` (`UI_EV_EXPORT_DIR`, `UI_EV_WORKSPACE_DIR`, `UI_EV_SAVE_DONE`) instead of mutating `gui_app_t` directly.
- **Config persistence:** `persist_config_toml()` rewrites `~/.fly/config.toml` atomically — always call both `fly_runtime_profiles_write_toml()` and `fly_runtime_mcp_write_toml()` so saved profiles and `[mcp]` servers are preserved.
- **Counts:** `fly.modules` registers **16** default modules (13 core + 3 from `ext/`); `collect_slash_items()` returns **70** built-in slash items.
- **NanoSVG:** Does not render `<text>` inside SVGs; malformed SVGs fall back to syntax-highlighted source.
- **macOS `clang`/`python3` sandbox:** On this environment, `clang`, `python3`, network calls, and paths outside the workspace need elevated access outside the sandbox. Keep `make` invocations clean and single-purpose.
- **Test hygiene:** `fly_gui_self_test()` asserts zero missing glyphs across all 9 Indic scripts, Kannada conjunct clustering (`ಕ್ಷ`), layout pinning under 3200px overflow, `viz`, `widget`, `syntax` (temp-file diff apply/revert), `svg`, `image` (`stb_image` BMP+PNG), `markdown`, `links`, `export`, `editing`, `slash`, `favorites` (`:memory:` SQLite), and `docs` (embedded + FTS5). Keep adding a focused check here whenever adding a GUI module.
