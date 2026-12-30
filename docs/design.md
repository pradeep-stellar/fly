# fly Design

Current design notes for the agent harness. Historical core and GUI specs live in [`SPEC.md`](../SPEC.md) and [`GUI_SPEC.md`](../GUI_SPEC.md). User-facing commands and config stay in [`commands.md`](commands.md) and [`config.md`](config.md).

## Agent harness

fly is a Pi-style coding agent: a loop that sends the conversation to a model, runs the tools it calls, and appends the results. The human-facing side stays complete (GUI, approvals, diffs, sessions). The model-facing side should stay small.

## FreeHand

[microsoft/FreeHand](https://github.com/microsoft/FreeHand) ([paper](https://arxiv.org/abs/2612.02442)) argues that a frontier model does better when the harness decides less. Its model-facing surface is a short descriptive prompt, one `bash` tool whose timeout the model sets, a transcript the model can edit, and a per-request meter of context, tokens, cost, and time. fly studied that design and borrowed the parts that fit a GUI agent with approvals, structured diffs, and SQLite history.

### Ideas considered

| Idea | Decision |
| --- | --- |
| Mostly descriptive prompt, routing left to tool descriptions | Implemented, with one line in the prompt and one in the `script` description still pointing `bash` at project commands |
| Per-request meter the model can see | Implemented |
| Model-set `bash` timeout, including detached jobs | Implemented (timeout already existed; the model is now told) |
| Compact only when the conversation would overflow the window | Implemented (before each call, with one retry on overflow) |
| One `bash` tool only; drop `read` / `edit` / `write` | Not implemented |
| Editable `transcript.json` as the model's memory | Not implemented |
| No sandbox and no approval prompt | Not implemented |
| Stop registering MCP tool schemas on the model; reach MCP from bash | Deferred, with trigger |
| Optional lean tool set (`glob` / `grep` / `ls` off) | Deferred, with trigger |
| Default `short_output` off so the model sees full command output | Deferred, with trigger |

### Implemented

**Descriptive prompt.** [`src/modes/runtime.c`](../src/modes/runtime.c) describes the loop, the `fly_docs` boundary, the `script` tool, `bash`, and the meter. It no longer tells the model which tool to use for files or the web, but it still says `bash` runs project commands, and the `script` tool description ends with "Use bash for project commands." Project `AGENTS.md` / `CLAUDE.md` still load after trust checks.

**Meter.** Before each model call (including each tool step inside one user turn), fly appends a `[meter]` user message: `call` number (1 for the first model call after the latest prompt; it increments per assistant message and restarts on the next prompt or session), context used against the model window as tokens and percent (provider-reported context of the last reply plus appended text and tool declarations; local estimate when no report exists), input / cache-read / output tokens and cost for the current turn (reset on prompt start), cumulative input / output tokens and cost for the session, and elapsed time since the prompt started. The line is request-only: it is not written to session history (`entries`) and does not appear as a chat block. It does appear in opt-in X-ray wire capture when that capture is enabled, because providers store the request body in SQLite `blobs` and the meter changes that body each call. The GUI footer is unchanged.

**Bash timeout.** [`src/modules/tools/bash.c`](../src/modules/tools/bash.c) runs `/bin/sh -c` (not bash) and already accepted `timeout` (default 120 seconds). The tool description and schema now say `/bin/sh`, explain `timeout`, and mention detached jobs. See [`commands.md`](commands.md).

**Overflow compact.** Auto-compact used to fire at 80% of the context window. It now runs before every model call, including mid-turn tool loops, when `context + reserve >= window`, where `reserve = min(max_tokens + window/16, window/2)` (`max_tokens` defaults to 8192 when unset). Context is the provider-reported input + cache + output size of the last reply plus an estimate of messages appended since; the estimate counts tool declarations, thinking text, and about 1200 tokens per image. Compaction keeps roughly 16k recent tokens, backs the cut up so it never starts on a `tool_result`, summarizes with the auxiliary model when credentials exist (falling back to an excerpt), records a compaction entry in SQLite while keeping older entries, and re-adds the current tool declarations to the next request. A provider context-overflow error before any streamed token forces one compaction and retries once. `/compact` still works for the user.

### Not implemented

**Bash-only tools.** fly keeps `read`, `edit`, and `write`. Actionable diffs, hunk apply, and the Changes panel depend on structured edit results. FreeHand's one-tool design also loses on weaker models, which fly still serves.

**Editable transcript file.** Sessions live in SQLite. The GUI stream, FTS5, rewind, and X-ray need that history. A later prune action could shorten what is sent next without deleting the user's record.

**No approvals.** fly keeps `ask` / `readonly`, allow lists, and the macOS sandbox. FreeHand leaves the boundary to a container or VM.

### Deferred, with trigger

- **Model-side pruning.** Request-only prune (`fly prune <ids>` or a small tool) would shorten what is sent next without deleting entries. Trigger: context stays above 80% right after compaction, or users ask for model-controlled forgetting.
- **FreeHand profile for frontier models (`harness = "guided" | "freehand"`).** The borrows apply to all models today. Trigger: evals show weaker local models regress against the current prompt and tool set; gate the lean prompt and tool route behind config while keeping approvals and the GUI.
- **MCP schemas off the model / lean tool set / `short_output` off by default.** MCP tools are still registered, `glob` / `grep` / `ls` stay on, and `short_output` stays on. Trigger: static prompt-prefix tokens from MCP schemas or optional tools show measurable cost, or a user asks for a leaner default.

### Kept on purpose

Approvals, sandbox, structured diffs, Git panel, rewind, X-ray, Indic GUI, and SQLite sessions are fly product choices. FreeHand's split of a small model surface and a complete UI matches fly's GUI; the borrows above apply that split to the harness without dropping those surfaces.

### Tests and acceptance

- Meter line shape, call counting, context/window percent, turn vs session scopes, and absence from stored session entries.
- Auto-compaction threshold, mid-turn trigger, tool-call group preservation, and one retry on a context-overflow error.
- `script` temp isolation across parallel calls, output cap preserving the JSON envelope, saved `output:<id>` for truncated output, and sandbox/readonly behavior.

## Shell and `fly script`

The tool named `bash` runs `/bin/sh -c` in [`src/modules/tools/bash.c`](../src/modules/tools/bash.c). That POSIX shell is the process launcher for `git`, compilers, package managers, and project tests. An embedded environment cannot replace it. fly already ships one beside it: [`fly script`](commands.md) and [`include/fly/script.h`](../include/fly/script.h).

### Why the shell stays

- The workspace is full of existing CLIs. Rebuilding them inside fly would be a second operating system.
- Models already write shell. A new language has a cold start, especially on weaker models.
- One string in, stdout/stderr and an exit code out, can start anything the machine can run.
- Approvals, allow lists, timeouts, process-group kill, and the macOS sandbox already wrap this path.

### Limits of Bash / `sh` for an agent

- Values are strings. JSON, arrays, and binary data are awkward. Word splitting, globbing, and quoting fail in ways that look like tool bugs.
- fly runs `/bin/sh`, not Bash. Arrays, `[[ ]]`, and many Bashisms are not portable. macOS `/bin/sh` is not GNU Bash. `pipefail` is not POSIX.
- The only return channel is text. A shell `sed` does not become an actionable diff the way `edit` does.
- Each call is a new process. State lives in files and the environment.
- Output is truncated or shortened. Interactive programs do not work.
- `sed`, `grep`, `date`, and `stat` flags differ on macOS and Linux. Optional tools such as `jq` or `rg` may be missing.
- A shell command is an open capability. The language has no capability boundary; quoting is the injection surface.

### What `fly script` already adds

`fly script` compiles a C file and runs it. With `fly/script.h` it links `libfly_script.a`: JSON, TOML, CSV, YAML, MessagePack, XML, PCRE2 with match limits, tree-sitter, lexbor HTML, zstd, miniz, utf8proc, Monocypher, and stb image read/write/resize.

That is already more structured than the shell: real types, parsers, ASTs, HTML, images, and crypto.

Limits of that path: before the `script` tool the model had to write C, save a file, and invoke the CLI through `bash`; there is still a compile step; there is no persistent VM across turns; `ftlc` headless builds omit the script libs; results are still stdout unless the script prints JSON.

### What the `script` tool adds

The `script` tool takes `source` or `path`, optional `args`, and a model-set `timeout`. It compiles and runs the program, then returns a JSON object with `ok`, `exit`, and either parsed `json` or `stdout`. Each call uses a private `mkdtemp` directory under `$TMPDIR`, so parallel tool calls and multiple GUI panes cannot overwrite each other's source or binary. Output is capped like `bash` (2000 lines / 50 KB) and the full text is saved as `output:<id>` when truncated, keeping the outer result valid JSON. If source includes an SDK header (such as `fly/script.h`) but `include/fly/script.h` or `build/libfly_script.a` is missing (for example an `ftlc` build), the result explains how to build the SDK instead of a raw compiler error. Compilation runs under the same sandbox as execution when confinement is on, so a `#include` cannot read saved keys either. `bash` stays the escape hatch for project commands. `edit` stays the path for file mutations the GUI can review. Approvals, readonly mode, and the macOS sandbox apply to `script` the same way they apply to `bash`.

A new VM (Lua, Wren, QuickJS) is a larger bet: another runtime, another sandbox, and models write less of it than C or shell. fly's constraint is vendored C23 that `ftlc` can build. The existing SDK already matches that.
