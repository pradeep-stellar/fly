# fly Design

Current design notes for the agent harness. Historical core and GUI specs live in [`SPEC.md`](../SPEC.md) and [`GUI_SPEC.md`](../GUI_SPEC.md). User-facing commands and config stay in [`commands.md`](commands.md) and [`config.md`](config.md).

## Agent harness

fly is a Pi-style coding agent: a loop that sends the conversation to a model, runs the tools it calls, and appends the results. The human-facing side stays complete (GUI, approvals, diffs, sessions). The model-facing side should stay small.

## FreeHand

[microsoft/FreeHand](https://github.com/microsoft/FreeHand) ([paper](https://arxiv.org/abs/2612.02442)) argues that a frontier model does better when the harness decides less. Its model-facing surface is a short descriptive prompt, one `bash` tool whose timeout the model sets, a transcript the model can edit, and a per-turn meter of context, tokens, cost, and time. fly studied that design and borrowed the parts that fit a GUI agent with approvals, structured diffs, and SQLite history.

### Ideas considered

| Idea | Decision |
| --- | --- |
| Descriptive prompt with no tool-routing rules | Implemented |
| Per-turn meter the model can see | Implemented |
| Model-set `bash` timeout, including detached jobs | Implemented (timeout already existed; the model is now told) |
| Compact only when the conversation would overflow the window | Implemented |
| One `bash` tool only; drop `read` / `edit` / `write` | Not implemented |
| Editable `transcript.json` as the model's memory | Not implemented |
| No sandbox and no approval prompt | Not implemented |
| Stop registering MCP tool schemas on the model; reach MCP from bash | Considered, deferred |
| Optional lean tool set (`glob` / `grep` / `ls` off) | Considered, deferred |
| Default `short_output` off so the model sees full command output | Considered, deferred |

### Implemented

**Descriptive prompt.** [`src/modes/runtime.c`](../src/modes/runtime.c) describes the loop, the `fly_docs` boundary, `fly script`, and the meter. It no longer tells the model which tool to use for files, the web, or local commands. Project `AGENTS.md` / `CLAUDE.md` still load after trust checks.

**Meter.** Before each model call, fly appends a `[meter]` line: turn, estimated context tokens, input / cache / output tokens, provider-reported cost when known, and elapsed time. The line is request-only. It is not stored in SQLite and does not appear as a chat block. The GUI footer is unchanged.

**Bash timeout.** [`src/modules/tools/bash.c`](../src/modules/tools/bash.c) already accepted `timeout` (default 120 seconds). The tool description and schema now say so, and mention detached jobs. See [`commands.md`](commands.md).

**Overflow compact.** Auto-compact used to fire at 80% of the context window. It now runs only when estimated context is at or over the window. `/compact` still works for the user.

### Not implemented

**Bash-only tools.** fly keeps `read`, `edit`, and `write`. Actionable diffs, hunk apply, and the Changes panel depend on structured edit results. FreeHand's one-tool design also loses on weaker models, which fly still serves.

**Editable transcript file.** Sessions live in SQLite. The GUI stream, FTS5, rewind, and X-ray need that history. A later prune action could shorten what is sent next without deleting the user's record.

**No approvals.** fly keeps `ask` / `readonly`, allow lists, and the macOS sandbox. FreeHand leaves the boundary to a container or VM.

### Deferred

MCP tools are still registered on the model. A bash-side MCP path would shrink the static prefix. `glob` / `grep` / `ls` stay on by default. `short_output` stays on by default.

### Kept on purpose

Approvals, sandbox, structured diffs, Git panel, rewind, X-ray, Indic GUI, and SQLite sessions are fly product choices. FreeHand's split of a small model surface and a complete UI matches fly's GUI; the borrows above apply that split to the harness without dropping those surfaces.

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

Current limits of that path: the model had to write C, save a file, and invoke the CLI through `bash`; there is a compile step; there is no persistent VM across turns; `ftlc` headless builds omit the script libs; results are still stdout unless the script prints JSON.

### What the `script` tool adds

The `script` tool takes `source` or `path`, optional `args`, and a model-set `timeout`. It compiles and runs the program, then returns a JSON object with `ok`, `exit`, and either parsed `json` or `stdout`. `bash` stays the escape hatch for project commands. `edit` stays the path for file mutations the GUI can review. Approvals, readonly mode, and the macOS sandbox apply to `script` the same way they apply to `bash`.

A new VM (Lua, Wren, QuickJS) is a larger bet: another runtime, another sandbox, and models write less of it than C or shell. fly's constraint is vendored C23 that `ftlc` can build. The existing SDK already matches that.
