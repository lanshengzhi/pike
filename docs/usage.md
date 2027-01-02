# Use Pike from a terminal or script

Run `pike` in your workspace. For a [development build](../README.md), substitute `./build/dev/pike`. `PIKE_PROVIDER=mock` gives a canned reply without calling a model service. Configured tools, MCP servers and hooks remain available.

## Choose how to run

| Task | Invocation | Input | Output |
| --- | --- | --- | --- |
| Work interactively | `pike` | Terminal editor, optional launch prompts | Terminal UI |
| Get the agent's last answer | `pike -p` or `pike --mode text` | Prompts, `@file`, piped text | Final assistant text |
| Observe an agent run | `pike --mode json` | Same as text mode | One JSON event per line |
| Drive a session from an application | `pike --mode host` | Host Protocol frames on stdin | Responses, events and interaction requests |
| Generate text directly | `pike generate` | Text or a JSON request | Text or one JSON result with `--json` |

Without a mode flag, Pike opens the UI when **both stdin and stdout are terminals**. Redirect either stream and Pike uses text mode. With no input, plain noninteractive `pike` prints help. Explicit print modes require input. `host` rejects positional prompts and `-p`.

Agent runs can execute commands and change files. Print mode has no operator to answer approval requests. Review [tool selection and permissions](tools.md) before automating it. `--no-session` keeps [session history](sessions.md) in memory and still allows tool effects.

When stdout or stderr is a terminal, Pike removes control sequences from outside text. An unfinished sequence stops at the end of its line. It replaces other controls and hidden or direction-changing characters with `?`, keeping line breaks and tabs for layout. This applies to model replies, names, paths, Lifecycle Hook messages and errors. Decision prompts show escapes such as `\x1b` and `\u{202e}` so you can inspect the original text. Pike adds its own colors after cleaning the text. Each stream redirected to a pipe or file receives its original bytes.

## Work in the terminal

Run `pike` for the default UI or `pike --tui-mode regular` for the inline UI. Enter submits a prompt. Use `/help` for commands, `/hotkeys` for active bindings, `/settings` for preferences and `/quit` to exit.

- In either terminal mode, wait for the whole question to appear and leave the keyboard quiet for 500 ms before answering. Each early key restarts the wait. Text stays in the draft and Enter adds a line. A paste cannot confirm a choice. Ctrl+C interrupts a run immediately, and you can close Pike while it waits. Every new question starts its own wait.
- While a run is active, Enter queues a Steering Message for delivery after the current response and tool batch. Alt+Enter queues a Follow-Up Message for when no tool work or steering remains. See [interrupting and recovering](sessions.md#recover-after-an-interruption).
- Type `@` to complete a file path or `$` to select a Skill. Use `/<name>` to run a Prompt Template. Session commands include `/compact`, `/reload` and `/trust`.
- While idle, `!pwd` runs a shell command and includes its result in model context. `!!pwd` excludes it from model context. Both leave a session record.
- `Ctrl+G` opens an external editor on the draft (`tui.external_editor` string, then `$VISUAL`, then `$EDITOR`). Pike hands over the terminal while the editor runs and keeps the agent loop responsive. A normal editor exit loads the saved draft; a non-zero exit or read failure keeps the original draft. Edits are never auto-submitted.

### Keyboard keys versus process signals

Keyboard Ctrl+C and process signals follow separate paths, even while an external editor is open:

- **Keyboard Ctrl+C inside Pike:** copies a selection first when one exists. Otherwise, if a run is active it interrupts the run and holds queued messages; when idle it clears a non-empty draft first, then a second Ctrl+C on an empty draft exits `0`. `Ctrl+D` with an empty editor and no attachments also requests normal exit.
- **Process signals from outside (`kill`, terminal hangup):** Pike handles `SIGINT`, `SIGTERM` and `SIGHUP` by exiting `130`, `143` and `129` respectively. Before exiting it restores terminal attributes, cursor visibility, keyboard protocol, bracketed paste, mouse and screen modes. This applies whether Pike is idle, running work or holding an external editor open. Only while an external editor is open does keyboard Ctrl+C typed at the terminal go to the editor; an external `kill -INT` or tty-injected signal (`TIOCSIG`) still exits Pike with `130` at once.
- **Signals during an external editor:** Pike does not wait for the editor to close. It terminates the editor and its child processes (including wrapper scripts that do not `exec` their editor) and reaps the direct child, discards partial editor output so Pike's original draft is not replaced by unsaved editor text, removes the temporary draft directory and exits without resuming raw input. Unsaved text inside the editor itself can be lost.
- **Exit output in fullscreen:** normal operator exits honor `tui.fullscreen_exit_output`: `"transcript"` (default) prints the transcript on the main screen, and `"resume_hint"` prints `Resume this session with: pike --session <id>` for a durable session (nothing for an in-memory `--no-session` session). Signals, terminal disconnect/EOF and other non-zero exits never replay the conversation. Regular mode (`--tui-mode regular`) always keeps native scrollback without replaying the transcript on exit.

## Pass prompts and files

```sh
PIKE_PROVIDER=mock pike -p --no-session 'Say hello'
printf '%s\n' 'Build passed' | PIKE_PROVIDER=mock pike --mode json --no-session 'Summarize this'
```

Quote each prompt as one shell argument. `pike -p 'Draft a plan' 'Shorten it'` submits two prompts in sequence in the same session and prints only the last answer. Use `--` to end option parsing before text beginning with `-`.

In the TUI, press `Esc` or `Ctrl+C` to interrupt loading startup files. Pike reads `@path` arguments in order and attaches recognized images and PDFs to the first prompt.

Pike reads piped stdin through EOF. The first prompt combines trimmed stdin, all `@path` arguments in order, then the first text argument. For example, `pike -p @README.md 'List the prerequisites'` includes the file contents. Recognized images and PDFs become [attachments](sessions.md#keep-media-with-a-session). `--` still allows `@path` expansion. To discuss a literal `@name`, use a longer argument such as `'Explain @name'`.

## Check completion in a script

Keep stdout separate from stderr, which carries print diagnostics and warnings. Check the exit status even when stdout contains data.

| Local print exit | Meaning |
| --- | --- |
| `0` | Successful completion |
| `1` | Failed or aborted run, JSON output error or final answer truncated by the model's output limit. Text mode prints any truncated answer. |
| `2` | Invalid invocation, unreadable input or startup failure |

With `--mode json`, read the initial `snapshot` and subsequent `patch` events through EOF. For each admitted prompt, match `patch.turn_id` and look for `patch.kind` equal to `run_finished`. Its `outcome` is `completed`, `aborted`, `truncated` or `error`. A reply that reaches the output limit reports `truncated` with `finish_reason` set to `length`. A text delta alone gives no completion guarantee.

To estimate usage for this invocation, take the latest `turn_telemetry_updated` patch carrying `turn_telemetry.billed_usage` for each new turn ID. Exclude earlier history and repeated totals. Context occupancy describes the latest eligible call. Check `cost_source` for estimates. Missing usage or `has_known_cost: false` leaves the charge unknown.

## Connect an application

Start one `pike --mode host` process per independent Agent. The application schedules work across processes. Send `initialize` and follow the [Host Protocol](host-protocol.md). A successful prompt response acknowledges submission. Watch events for completion and answer interaction requests on the same connection.

## Generate one result

```sh
PIKE_PROVIDER=mock pike generate --prompt 'Suggest a title'
printf '%s\n' '{"prompt":"Suggest a title","max_tokens":32}' | PIKE_PROVIDER=mock pike generate --json
```

Plain `generate` uses `--prompt`, space-joined positional text or, if neither is present, piped text. With `--json` and no command-line prompt, send one request object on stdin. Command-line options such as `--model` and `--timeout-ms` override corresponding fields. `--timeout-ms` adds a caller deadline that includes attachment loading. The [inference request idle and transfer limits](configuration.md#limit-inference-request-time) always apply. The default path uses no agent tools and saves no session. At the model's output limit, unstructured `generate` prints the partial reply and exits with status 1. With `--json`, check `outcome` for `truncated` before using the result.

- On success, read `text` and check `provider` and `model` for the selected route. `response_model` is the identity reported upstream when available. Check optional `usage` and `warnings`. Generate exits `0` on success, `1` on execution, model, truncation, output or request-validation failure (and for incomplete, refused, filtered, empty or tool-only model replies even when partial text is non-empty), and `2` on invalid command-line arguments, stdin input errors or malformed stdin request JSON. JSON errors appear under `error` on stdout with `--json`. Plain-text errors go to stderr without `--json`. Check the exit status in both cases.
- `--json` only selects the JSON result envelope; it does not require model text to be JSON and omits `json` from the result unless `output_schema` is set. For a structured result, include `"output_schema":{"name":"answer","json_schema":{"type":"object"},"strict":true}` in the request. Pike forwards the schema natively (`strict` is sent as the requested wire constraint) and requires `text` to be exactly one complete JSON value — an object, array, string, number, boolean or `null` — surrounded only by JSON whitespace (space, tab, LF, CR). Fenced JSON, prose before or after a value, multiple values, non-JSON whitespace such as `\f` or `\v`, malformed or truncated text, and length-truncated or filtered finishes fail with exit `1`; Pike does not extract from fences or prose, repair text, choose among values or make a repair inference. `json` holds the parsed value (a `null` value stays present as `"null"`), while `text` keeps the reply text unchanged. Pike checks syntax only: a parseable value can still violate your schema (for example a missing required property or wrong type), so always validate `json` against your schema before using it.
- Use `attachments` for images or PDFs, for example `"attachments":[{"path":"chart.png"}]`. A rejected request can still trigger another call with text only or with the schema in the prompt on upstream HTTP 400; even such a fallback reply must satisfy the single-JSON-value and normal-completion rules above. `"investigate":{"cwd":"."}` enables multiple turns with read-only `read`, `grep`, `find` and `ls` tools. A single result in these cases can involve several billable calls.

The standalone command contacts the configured provider directly. Applications using a Resident Daemon can send [`daemon_generate_text`](host-protocol.md#generate-text) over its control socket. Both use the same [Generate request fields](../include/pike/cli/GenerateCommand.hpp).

### Gateway errors

For Model Discovery, Generate, Agent and summaries, Pike reports the failed step and error category. It includes the HTTP status, a recognized Gateway code and a validated retry delay when available. For example, a rate limit can appear as `Gateway inference RateLimited (rate_limit_exceeded) (HTTP 429) retry after 750 ms`. The CLI, TUI and Host use the same facts. Pike omits Gateway error bodies and free-form messages, including echoed prompts and credentials.

HTTP 413 indicates a request size limit. Pike needs a recognized context overflow code to classify it as a model context limit. For other failures, an unknown code or an unrecognized message leaves the HTTP status or stream failure as the basis for the category.

## Select a model and manage Pike

Use `pike --list-models --offline` to inspect the local Model Catalog. Combine the provider and full model ID as `pike --model 'provider/model-id'`. The agent also accepts model patterns, `--provider NAME` with `--model`, and a thinking suffix such as `:high`. An explicit `--thinking low` overrides that suffix. Use `--models 'provider/a,provider/b'` to limit cycling, or `/model` and `/thinking` in the UI.

- `pike provider list` shows configured providers. `pike probe --json --offline` reports local status and diagnostics. `pike --list-models --refresh` requests live discovery. `--offline` limits discovery and still permits model calls. See [configuration](configuration.md) for credentials and defaults.
- `pike mcp list --offline` inspects static server definitions. `pike hooks list` shows effective Lifecycle Hooks. `pike session --help` lists [session operations](sessions.md).
- `pike daemon --help` covers startup, status, sessions, execution and shutdown. Print and Host modes run in-process by default. `--daemon=auto` tries a running daemon without starting one. `--daemon=on` and `--daemon-key KEY` require a live daemon.

## Exit cleanup

Pike gives final cleanup one shared three-second deadline. This includes waiting for file workers after interruption. When the deadline expires, Pike exits and lists writes with unknown outcomes on stderr. Check the named files before retrying. For a tool that never acquired a worker, see [Waiting for a worker](tools.md#waiting-for-a-worker).

## Process memory and environment

Every `pike` build by default — including Debug and sanitizer builds, and unless explicitly configured with `-DPIKE_PROCESS_DUMPABLE=ON` — marks its own process as not dumpable at startup (`prctl(PR_SET_DUMPABLE, 0)`, decision L5 Q322). Other programs of the same user that lack `CAP_SYS_PTRACE`, including commands run by the model, can then read neither Pike's environment (`/proc/<pid>/environ`) nor its memory (`/proc/<pid>/maps`, `/proc/<pid>/mem`), and cannot attach a debugger to it, whatever the system-wide `ptrace_scope` setting.

Protection runs immediately after the internal Codemode worker check, before argument parsing or any file, thread or network work. If disabling dumping fails, Pike writes an error naming `prctl(PR_SET_DUMPABLE, 0)` and its error string to stderr, writes nothing to stdout, and exits `2` — even for `--help` and `--version`, and before any inference request or session write. The Codemode worker is a separate process with its own [hardening](tools.md#run-a-script-or-a-hook).

Costs and limits:

- A protected `pike` produces no core dump on crash, and the same user cannot attach `gdb`, `lldb` or `strace` to it after startup.
- This does **not** protect secrets stored in files that the same user can read, such as credential stores, saved sessions, workspace files or logs. Keep secrets out of command arguments, project files and logs, and keep data directories private (see [configuration](configuration.md)).
- Child processes that Pike starts and `exec` run their own programs under normal Linux process protections; this does not hide a child's own environment or confine child environment variables. Keep unrelated secrets out of the environment you give Pike.

### Debugging with core dumps or an attached debugger

For local development only, configure a separate build directory with the explicit CMake option `-DPIKE_PROCESS_DUMPABLE=ON`:

```sh
cmake -S . -B build/debuggable -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPIKE_PROCESS_DUMPABLE=ON
cmake --build build/debuggable --target pike
```

A binary built with `PIKE_PROCESS_DUMPABLE=ON` leaves its process dumpable: core dumps, same-user debugger/`strace` attach and `/proc` memory and environment reads work as usual. This is a build-time choice only — **no environment variable** turns process protection on or off. Never ship or use a `PIKE_PROCESS_DUMPABLE=ON` build with real credentials.

## Protect traces

`PIKE_TRACE` can record request bodies and verbatim response bytes, including prompts, file contents, tool results and secrets. Selected credential headers are redacted. Keep the trace and its `.reqN` siblings private. Recording a live request can consume quota. To replay an existing compatible fixture, use `PIKE_PROVIDER=mock` with `PIKE_MOCK_SSE` set to its path.
