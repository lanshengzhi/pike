# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, single-threaded C++23 coding-agent runtime for Linux. It streams replies from OpenAI-compatible or Anthropic endpoints, executes workspace and MCP tools, and persists every conversation record to a branched SQLite WAL journal.

It is built around [**Agentic Ergonomics**](docs/agents/agentic-ergonomics.md): interfaces narrow enough that an agent cannot misread them, sub-second incremental builds, pinpoint test filtering, and failure output that names the exact `file:line` frame instead of burying it in a log.

> **Status:** `0.1.0`. The full tracer-bullet graph (spec [#16](https://github.com/lanshengzhi/pike/issues/16), tickets #1–#15) is implemented, and CI runs the complete suite on GCC and Clang 19. CLI flags and on-disk formats may still change before 1.0.

## Highlights

- **One thread, one reactor.** HTTP/SSE (`libcurl` `CURLM`), child processes (`pipe2` + `pidfd`), timers (`timerfd`), TTY input, and the nested QuickJS bridge all run on a single `epoll` `EventLoop`. No worker pools, mutexes, or condition variables in the core.
- **Exception-free error spine.** Every target compiles with `-fno-exceptions -fno-rtti`; fallible operations return `pike::Result<T>` / `pike::Status` (`std::expected`) carrying a structured `ErrorCode`, optional `retry_after_ms`, and a captured source-location frame chain.
- **Deterministic provider I/O.** An incremental, byte-boundary-invariant SSE parser feeds native OpenAI-compatible and Anthropic decoders. Recorded streams replay through the same parser in the `MockAdapter`, so a production edge case becomes a regression test without live credentials.
- **Workspace tools with real guards.** `read`, `write`, `edit`, `bash`, and an embedded QuickJS-ng `codemode` sandbox. `edit` applies one or more `oldText`/`newText` replacements per call, each matched against the original file and required to be unique and non-overlapping before anything is written. Paths are confined to the workspace (including symlink escapes), authorization is re-checked before every mutation, read-only tool groups run concurrently, and mutating tools stay in strict request order.
- **MCP on both transports.** `stdio` JSON-RPC servers and Streamable-HTTP servers register their tools as `mcp__<server>__<tool>`, with a POSIX loopback OAuth flow and a credential store.
- **Durable, branched sessions.** Records are ordered in SQLite WAL, the history is an in-memory tree, and `--resume` / `--fork` reopen or branch any earlier point without leaking sibling branches into the model context.
- **Structured recovery.** `RecoveryPolicy` retries transient failures with bounded exponential backoff (honoring `retry_after_ms`). `CompactionPlanner` runs LLM summarization on context overflow or when a configured context-window threshold is crossed, replaces only the old prefix, and keeps recent records (including complete tool-call/tool-result pairs).
- **Two frontends, one state stream.** Print mode and the interactive TUI both consume only `SessionCommand` input and a versioned `ReadModel` (`Base` + `Patch`) output. The TUI commits finalized blocks to native terminal scrollback and redraws only the active bottom region.
- **Offline verification loop.** A single `doctest` binary covers unit, protocol-replay, PTY, and end-to-end CLI/TUI seams with no API keys or external daemons.

## Requirements

| Requirement | Notes |
| --- | --- |
| Linux | Enforced at configure time (`epoll`, `pidfd`, `timerfd`, POSIX only) |
| CMake ≥ 3.25 | Minimum declared by the project; FetchContent supplies dependencies |
| Ninja | The verification script configures with `-G Ninja` |
| C++23 compiler | GCC ≥ 13, or Clang ≥ 19 when using libstdc++ ([`<expected>` gate](https://github.com/lanshengzhi/pike/blob/main/.github/workflows/verify.yml)) |
| libcurl development headers | System package, e.g. `libcurl4-openssl-dev` |
| git + network (first configure only) | FetchContent downloads the vendored-by-source dependencies |
| glibc `libutil` | PTY tests link `-lutil`; present in standard Debian/Ubuntu toolchains |
| `ccache`, `ld.lld` | Optional; both are auto-detected and used when present |

Third-party sources are fetched on the first configure into `$XDG_CACHE_HOME/pike-fetchcontent` (falling back to `~/.cache/pike-fetchcontent`). Override with `-DFETCHCONTENT_BASE_DIR=<path>`. Population is serialized per cache; dependency build outputs stay private to each top-level build directory. `ccache` is wired into the compilers automatically, so concurrent `git worktree` checkouts safely share downloads, sources, and object files.

## Build

```bash
cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/dev
./build/dev/pike --version
```

For a usable binary:

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release
./build/release/pike
```

There is no `install` target yet; run the binary from the build directory or copy it onto your `PATH`.

## Quick start

```bash
# 1. Offline sanity check — the mock provider needs no key or network.
PIKE_PROVIDER=mock ./build/dev/pike -p "hello"

# 2. Any OpenAI-compatible endpoint (base_url must include the API version prefix,
#    because pike appends /chat/completions).
PIKE_PROVIDER=openai \
PIKE_BASE_URL=http://127.0.0.1:1234/v1 \
PIKE_MODEL=qwen3-coder \
PIKE_API_KEY=local-key \
./build/dev/pike

# 3. Optional: a local gateway such as Magpie, which also exposes an
#    OpenAI-compatible /v1 endpoint. PIKE_ROUTER_URL also sends
#    X-Magpie-Session for upstream session affinity. Use a gateway key, not an
#    upstream key.
PIKE_PROVIDER=openai \
PIKE_ROUTER_URL=http://127.0.0.1:3425/v1 \
PIKE_MODEL=auto/deepseek-v4.1-flash \
PIKE_API_KEY="$MAGPIE_GATEWAY_KEY" \
./build/dev/pike

# 4. Anthropic Messages API.
PIKE_PROVIDER=anthropic \
ANTHROPIC_API_KEY=sk-ant-... \
ANTHROPIC_MODEL=claude-sonnet-4-5 \
./build/dev/pike
```

`pike` with both stdin and stdout attached to terminals starts the TUI. If either stream is redirected, a prompt runs in print mode automatically; without a prompt the CLI prints help instead of blocking a pipeline.

## CLI reference

| Command | Description |
| --- | --- |
| `pike` | Interactive TUI (TTY) or help text (non-TTY) |
| `pike "prompt"` | TUI with the prompt pre-filled, or print mode when a stream is redirected |
| `pike -p, --print "prompt"` | Run one or more prompts, write the final assistant text to stdout, exit |
| `pike models` | List configured model endpoints |
| `pike sessions` | List persisted sessions (read-only; never creates the database) |
| `-h, --help` | Help |
| `-v, --version` | Version |
| `--resume <SESSION_ID>` | Resume a persisted session (TUI, or print mode) |
| `--fork <RECORD_ID>` | Fork from an earlier record of the resumed session; requires `--resume` |
| `--` | End option parsing, so a prompt may start with `-` |

```bash
pike -p "explain the recovery policy"
pike -p --resume s-9b48be2b1044ee14 "continue where we left off"
pike -p --resume s-9b48be2b1044ee14 --fork r-209ea8bc05afa4fb "try the other approach"
git diff | pike -p "review this change"
pike -p @notes.md "summarize these notes"
pike -p "first prompt" "second prompt"
```

Print mode runs repeated prompt positionals in order in one session. Piped stdin is prepended to the first prompt, and each `@path` positional folds a text file into that first prompt; the final assistant answer is the only text written to stdout. Structured diagnostics and truncation warnings go to stderr as `Error[Code] (...): message` followed by numbered `file:line (function)` frames, or as a one-line warning.

Exit codes: `0` success, `1` failed prompt run or a final answer truncated at the model's output-token limit, `2` configuration or usage error.

## Interactive TUI

The TUI renders the editor, status bar, and live tool cards in place while finalized conversation blocks are committed permanently to native scrollback (see [ADR-0003](docs/adr/0003-ftxui-dom-with-main-screen-scrollback-flow.md)).

| Slash command | Action |
| --- | --- |
| `/model` | Open the model selector |
| `/model <id>` | Switch the model id |
| `/session` | Open the session selector (includes "+ new session") |
| `/session <id>` | Switch to a persisted session |
| `/compact [instructions]` | Summarize the active branch through the model, keep recent records, and optionally focus the summary on `instructions` |
| `/clear` | Close the session and start a fresh one |
| `/help` | Show the command hint in the status bar |
| `/exit`, `/quit` | Exit |
| `!<command>` | Run a shell command in the workspace without asking the model |

| Key | Action |
| --- | --- |
| `Enter` | Submit the editor, accept the selected completion, or queue a Steering message while a run is active |
| `Alt+Enter` | Queue a Follow-Up message; it is delivered when the run would otherwise settle |
| `Ctrl+J`, `Shift+Enter` | Insert a line break (`Ctrl+J` works on every terminal) |
| `↑` / `↓` | Move between visual lines; on the first/last line they walk input history |
| `Tab` | Open or refresh slash-command / `@path` completion |
| `Esc` | Cancel a completion or selector; otherwise interrupt the running turn |
| `Ctrl+C` | Interrupt a running turn; close an overlay; clear non-empty input; hint to exit |
| `Ctrl+D` | Exit when the editor is empty, otherwise delete at cursor |
| `Ctrl+L` | Clear the screen |
| `Ctrl+U` / `Ctrl+W` | Erase to the start of the line / delete the previous word |
| `←` `→`, `Home`, `End`, `Backspace`, `Delete` | UTF-8 aware cursor editing |

The editor is multi-line and scrolls with the caret, so long prompts stay editable inside a fixed bottom region. When idle, `Enter` submits the whole buffer; `Ctrl+J` (and `Shift+Enter` on terminals that report it) inserts a line break instead. While a run is active, `Enter` queues a Steering message and `Alt+Enter` queues a Follow-Up message; both are delivered by the session core at the next valid boundary. Slash commands and `!shell` remain idle-only. Queued-message review and `Alt+Up` restoration are not implemented yet.

### Input history and completion

Submitted prompts are kept in a process-local history: `↑` on the first line recalls the previous prompt, `↓` on the last line walks back to the draft you were typing. Nothing is written to disk, and blank or repeated prompts are not recorded.

Typing `/` at the start of the editor lists the slash commands; typing `@` anywhere lists workspace files. Both use the same inline selector: `↑`/`↓` to choose, `Enter` to accept, `Esc` to cancel. Accepting only edits the prompt, so a stray `Enter` never starts a run. File completion walks at most 2000 entries, 8 levels deep and 50 results, never follows directory symlinks, and skips `.git` and `node_modules`, so it stays inside the workspace. A fully typed command or path closes the list and leaves `Enter` to submit.

## Configuration

### Compaction

`CompactionPlanner::Config` (reachable from both `TurnEngine::Config::compaction`
and `SessionCoordinator::Config::compaction`) controls context compaction:

| Field | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | Enable automatic compaction (threshold and overflow); manual `/compact` still works |
| `context_window_tokens` | `0` | Model context window; `0` means unknown and disables proactive threshold checks |
| `reserve_tokens` | `16384` | Free-token margin below the window that starts proactive compaction |
| `keep_recent_tokens` | `20000` | Estimated tokens of the recent suffix kept verbatim |
| `max_proactive_compactions` | `2` | Proactive compactions allowed per Prompt Run |
| `max_record_bytes` | `4096` | Per-record cap in the summarization digest |
| `max_digest_bytes` | `32768` | Total digest cap; older records fall out first |
| `max_summary_bytes` | `8192` | Final summary ceiling |
| `token_estimator` | chars/4 | Optional model-runtime tokenizer hook |

Proactive checks run before a new prompt and after tool results, immediately
before the next model request. Reactive `ContextLengthExceeded` recovery still
runs afterwards and forces progress when the heuristic considers everything
recent. Unknown windows never trigger proactive compaction.

### Providers

`PIKE_PROVIDER` is required and selects the startup provider mode:

- `mock` — deterministic offline adapter (canned reply, recorded SSE, or scripted failure).
- `openai` — builds an in-process Model Runtime over every catalog endpoint. Each OpenAI-compatible endpoint appends `/chat/completions` to `base_url` and sends `Authorization: Bearer <key>` when a key is set. With `router: true`, requests also carry `X-Magpie-Session: <session-id>` for upstream session affinity. When `ANTHROPIC_API_KEY` and `ANTHROPIC_MODEL` are also set, the same runtime registers that Anthropic endpoint too.
- `anthropic` — native Messages API streaming. Configured through environment variables (`PIKE_API_KEY` / `ANTHROPIC_API_KEY`, `PIKE_MODEL` / `ANTHROPIC_MODEL`, optional `PIKE_BASE_URL` / `ANTHROPIC_BASE_URL`); it does not read `models.json`.

The TUI `/model` command validates the id against the Model Runtime and routes subsequent requests to that model's endpoint and provider. A model id that is not configured is rejected instead of being sent to the previous endpoint.

### `models.json`

Location: `$XDG_CONFIG_HOME/pike/models.json` (default `~/.config/pike/models.json`). Unknown keys are ignored; a missing file is not an error.

```json
{
  "default_model": "local-router",
  "models": [
    {
      "id": "local-router",
      "base_url": "http://127.0.0.1:1234/v1",
      "router": true,
      "api_key_env": "PIKE_API_KEY",
      "context_window": 128000,
      "max_output": 16384,
      "reasoning": "high"
    },
    {
      "id": "gpt-4o-mini",
      "base_url": "https://api.openai.com/v1",
      "api_key_env": "OPENAI_API_KEY"
    },
    {
      "id": "claude-sonnet",
      "api": "anthropic",
      "base_url": "https://api.anthropic.com",
      "api_key_env": "ANTHROPIC_API_KEY",
      "context_window": 200000,
      "max_output": 64000,
      "reasoning": "high"
    }
  ]
}
```

- `id` and `base_url` are required.
- `api` is `openai` (default) or `anthropic`; `provider` is accepted as an alias.
- `router: true` marks an OpenAI-compatible routing gateway: requests also carry `X-Magpie-Session: <session-id>` so the gateway can keep one upstream session. Use it for Magpie or any gateway with the same affinity header.
- `context_window` / `max_output` describe the model limits exposed to session compaction.
- `reasoning` is the highest supported unified thinking level (`off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`), and `thinking_format` optionally overrides the wire mapping (`openai_effort` or `anthropic_budget`).
- Use `api_key_env` to read a key from the environment, or `api_key` to inline one.
- `PIKE_BASE_URL` / `PIKE_ROUTER_URL` inject additional endpoints at load time; `PIKE_MODEL` sets the default model and wins over `default_model`.
- Check the result with `pike models` (the default endpoint is marked with `*`).

### `mcp.json`

Location: `$XDG_CONFIG_HOME/pike/mcp.json`, or the path in `PIKE_MCP_CONFIG` (a missing explicit path is an error). Every server name must match `[A-Za-z0-9_-]{1,64}` and be unique.

```json
{
  "servers": [
    {
      "name": "files",
      "transport": "stdio",
      "command": "/usr/local/bin/mcp-files",
      "args": ["--root", "."]
    },
    {
      "name": "remote",
      "transport": "http",
      "url": "https://example.com/mcp"
    },
    {
      "name": "oauth",
      "transport": "http",
      "url": "https://example.com/protected-mcp",
      "oauth": {
        "client_id": "pike-cli",
        "authorization_endpoint": "https://example.com/oauth/authorize",
        "token_endpoint": "https://example.com/oauth/token",
        "scope": "mcp:tools"
      }
    }
  ]
}
```

- `stdio` servers require `command`; `http` servers require an `http(s)` `url` and no `command`.
- Optional limits: `initialize_timeout_ms`, `request_timeout_ms`, `max_frame_bytes`, `max_stderr_bytes` (stdio), `max_response_bytes` (http).
- OAuth uses an ephemeral loopback listener at `http://127.0.0.1:<port>/callback`; the frontend surfaces the authorization URL. Tokens are refreshed as needed and stored in the credential file with owner-only permissions.
- Discovered tools are advertised to the model as `mcp__<server>__<tool>`.

### Environment variables

| Variable | Purpose |
| --- | --- |
| `PIKE_PROVIDER` | `mock`, `openai`, or `anthropic` (required) |
| `PIKE_MODEL` | Default model id |
| `PIKE_API_KEY` | Bearer key for `openai`; fallback key for `anthropic` |
| `PIKE_BASE_URL` | Direct OpenAI-compatible base URL, or Anthropic base URL override |
| `PIKE_ROUTER_URL` | Register a router endpoint (`router: true` semantics) |
| `ANTHROPIC_API_KEY`, `ANTHROPIC_MODEL`, `ANTHROPIC_BASE_URL` | Anthropic fallbacks; with `PIKE_PROVIDER=openai`, a complete key+model pair also registers an Anthropic route alongside the catalog |
| `PIKE_THINKING_MAX` / `PIKE_REASONING_MAX` | Highest unified thinking level advertised for env-discovered endpoints (`off` by default) |
| `PIKE_THINKING_DOWNGRADE` | `1` clamps an unsupported level to the model ceiling; `0` rejects it |
| `PIKE_CONTEXT_WINDOW`, `PIKE_MAX_OUTPUT` | Model limits for the explicit `PIKE_PROVIDER=anthropic` route |
| `PIKE_WORKSPACE` | Workspace root for tools (default: current directory) |
| `PIKE_MCP_CONFIG` | Explicit `mcp.json` path |
| `PIKE_MCP_CREDENTIALS` | MCP credential store path |
| `PIKE_SESSION_DB` | Session journal path |
| `PIKE_TRACE` | Record provider HTTP/SSE traffic to a replayable file |
| `PIKE_RECOVERY_MAX_RETRIES` | Print mode: retry budget after the first attempt (default `4`; `0` disables retries) |
| `PIKE_MOCK_SSE` | Replay one recorded `.sse` file |
| `PIKE_MOCK_SSE_DIR` | Replay `turn-0.sse`, `turn-1.sse`, … as successive model turns |
| `PIKE_MOCK_FORMAT` | Fixture dialect: `openai` (default) or `anthropic` |
| `PIKE_MOCK_ERROR` | Script a terminal failure, e.g. `RateLimited:slow down` |
| `PIKE_MOCK_CAPTURE_DIR` | Write every mock request to `request-<n>.json` for assertions |
| `PIKE_BUILD_DIR`, `PIKE_BUILD_TYPE` | Build directory and type used by `scripts/check.sh` |

### Files and paths

| Path | Contents |
| --- | --- |
| `$XDG_CONFIG_HOME/pike/models.json` | Model catalog |
| `$XDG_CONFIG_HOME/pike/mcp.json` | MCP server definitions |
| `$XDG_DATA_HOME/pike/sessions.db` | SQLite WAL session journal |
| `$XDG_STATE_HOME/pike/mcp-credentials.json` | OAuth tokens for MCP servers |
| `$XDG_CACHE_HOME/pike-fetchcontent/` | Shared FetchContent downloads and source checkouts; build outputs are local |
| `build/dev/` | Default local build tree (`pike`, `pike_tests`, fixture servers) |

`XDG_*` variables fall back to `~/.config`, `~/.local/share`, `~/.local/state`, and `~/.cache`.

## Architecture

pike is a strict acyclic DAG. The Headless Core knows nothing about terminals, and the frontends touch session state only through commands and the Read Model.

| Target | Responsibility |
| --- | --- |
| `pike_support` | `Result<T>` / `Status` error spine, `epoll` `EventLoop`, timers, subprocesses, `libcurl` multi-socket transport |
| `pike_ai` | Product-neutral inference types, SSE parser, OpenAI-compatible and Anthropic adapters, model catalog, mock adapter, trace recorder |
| `pike_tools` | Five-stage Tool Pipeline, built-in workspace tools, QuickJS codemode sandbox, MCP clients and OAuth |
| `pike_session` | Conversation records, branched history, context compiler, turn engine, recovery and compaction, SQLite journal, session coordinator, Read Model |
| `pike_frontend_cli` | Argument parsing, `models` / `sessions` commands, print mode |
| `pike_frontend_tui` | Terminal input/renderer, main-screen scrollback flow, multi-line editor, input history, completion, selectors and slash commands |
| `pike` | Composition root and entry point |
| `pike_tests` | Single `doctest` binary spanning unit, protocol replay, PTY, and E2E seams |

Invariants enforced by the build:

- All targets compile with `-fno-exceptions -fno-rtti` and `-Wall -Wextra -Wconversion -Werror=return-type`.
- `<curl/curl.h>`, `<sqlite3.h>`, and `<quickjs.h>` never appear in public headers.
- `pike_support` → `pike_ai` → `pike_tools` → `pike_session`; lower layers never depend on higher ones, and the core never links FTXUI or a frontend.
- `CMakeLists.txt` runs an automated boundary check at configure time and writes the verified target graph to `build/dev/pike_target_graph.txt`.

Read [GLOSSARY.md](GLOSSARY.md) for the domain vocabulary and [docs/adr/](docs/adr/) for the decisions behind the reactor, dependency strategy, scrollback flow, and single read model.

### Run lifecycle and message queue

One `SubmitPrompt` admitted from an idle session starts one **Prompt Run**: a `TurnEngine` invocation that owns the model loop, its tool batches, structured recovery, and compaction. The Read Model's `queued_prompts` disambiguates two endings:

| Ending | Read Model |
| --- | --- |
| Low-level run stopped (interrupt, provider failure) | `status == kIdle`, `queued_prompts` may be non-empty, `settled() == false` |
| Settled | `status != kRunning` and `queued_prompts` empty, `settled() == true` |

A `SubmitPrompt` that arrives while a run is active is never rejected; its `delivery` class decides where it lands:

- `PromptDelivery::kSteer` (default) — injected after the current assistant response **and all of its tool calls** complete, before the next model request.
- `PromptDelivery::kFollowUp` — injected only when no tool work and no steering message remain, i.e. when the run would otherwise settle.

One message is delivered per boundary (steering first). Injected messages become ordinary `UserPromptRecord`s, so a resume replays exactly the context the model saw. The queue is projected into every Base and published as `QueuedPromptsChanged` patches; it survives an abort so a frontend can render and retrieve pending messages later, and `ClearQueuedPrompts` drops it without starting work. `SessionCoordinator::Config::max_turns` is an optional safety bound on model requests per run — unset by default, so long tool chains and steering continuations are not cut off.

## Development

```bash
./scripts/check.sh                        # Incremental build + full suite, one-line summary
./scripts/check.sh "*SseParser*"          # Build + only matching doctest cases
./scripts/check.sh "*Session*" "*chunk*"  # Filter by test case and subcase pattern
./build/dev/pike_tests -tc="*Result*"     # Direct binary for sub-10ms iteration
./build/dev/pike_tests --list-test-cases  # Discover case names
```

`check.sh` configures the build if needed, builds quietly, runs tests, and prints only a summary on success or the filtered diagnostic chain on failure. Use `PIKE_BUILD_DIR` and `PIKE_BUILD_TYPE` to target another tree.

The suite is fully offline. It uses the mock adapter, recorded SSE fixtures, real POSIX pipes/processes, loopback sockets, a headless PTY, and deterministic fake MCP servers (`pike_fake_mcp_server`, `pike_fake_mcp_http_server`). CI runs the complete suite three times in a row on GCC and Clang 19, plus a cold-cache leg that simulates a fresh clone.

Live provider checks are separate and optional: they need real credentials or a local gateway, spend real quota, and are never part of `check.sh`. Use print mode with a temporary `PIKE_SESSION_DB`, workspace, and gateway key to exercise real streaming, tools, resume, and compaction without touching normal sessions.

Record a live stream and turn it into a fixture:

```bash
# with the provider's env already configured
PIKE_PROVIDER=anthropic PIKE_TRACE=/tmp/session.sse ./build/dev/pike -p "diagnose this"
PIKE_PROVIDER=mock PIKE_MOCK_FORMAT=anthropic PIKE_MOCK_SSE=/tmp/session.sse \
  ./build/dev/pike -p "replay"
```

Credential headers are redacted in traces (`Authorization`, `Proxy-Authorization`, `X-Api-Key`, and the cookie family). Each traced request gets its own file — request 0 uses `<path>`, request N uses `<path>.reqN` — so concurrent response streams never interleave and every file replays standalone.

### Repository layout

```text
src/app/               entry point
src/support/           reactor, drivers, Result diagnostics
src/ai/                SSE parsing, adapters, catalog, tracing
src/tools/             tool pipeline, codemode, MCP
src/session/           records, history, compiler, journal, coordinator
src/frontend/cli/      print mode and CLI commands
src/frontend/tui/      terminal input/renderer, editor, history, completion, TUI app
include/pike/          public headers, mirrored by layer
tests/                 doctest suites, fixtures, fake MCP servers
cmake/                 compiler options, dependencies, boundary check
scripts/check.sh       verification loop runner
docs/                  ADRs and agent-facing process docs
```

## Documentation

- [AGENTS.md](AGENTS.md) — operational playbook: verification commands, engineering rules, layering.
- [GLOSSARY.md](GLOSSARY.md) — authoritative domain vocabulary.
- [Agentic Ergonomics standard](docs/agents/agentic-ergonomics.md) — six dimensions, review evidence, lifecycle gates.
- [docs/adr/](docs/adr/) — architecture decision records.
- [docs/agents/](docs/agents/) — issue tracker, triage conventions, and the ergonomics standard.
- [Spec issue #16](https://github.com/lanshengzhi/pike/issues/16) — full architecture spec and task graph.

## Limitations and non-goals

- **Linux only.** Windows and macOS are out of scope; the core targets `epoll` and POSIX primitives directly.
- **No packaging.** No `install` rules, containers, or release artifacts yet.
- **Configured model APIs only.** `/model` routes among configured OpenAI-compatible and Anthropic endpoints; other provider protocols are not implemented.
- **Proactive compaction needs model metadata.** Model Runtime populates `context_window_tokens` when the selected endpoint declares it; unknown windows fall back to `ContextLengthExceeded` recovery. `reserve_tokens`, `keep_recent_tokens`, and the token estimator remain configurable through `CompactionPlanner::Config`.
- **Minimal session management.** `pike sessions` lists only; there is no delete, rename, or export command.
- **Process-local input history.** `↑`/`↓` walk the prompts submitted in the current process; history is not persisted across restarts.
- **Minimal queue display.** Enter submits Steering messages and Alt+Enter submits Follow-Up messages; queued-message review and Alt+Up restoration are not implemented yet.
- **No subagents or plugin system.** Tools are the five built-ins plus configured MCP servers.
- **No legacy `pi` JSONL compatibility.** SQLite WAL is the sole authoritative session store.

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
