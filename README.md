# pike

[![verification](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml/badge.svg)](https://github.com/lanshengzhi/pike/actions/workflows/verify.yml)

**pike** is a deterministic, single-threaded C++23 coding-agent runtime for Linux. It streams replies through a local Model Gateway (`magpie` by default), executes built-in and MCP tools, and persists every conversation record to a branched `pi` JSONL v3 session file.

It is built around [**Agentic Ergonomics**](docs/agents/agentic-ergonomics.md): interfaces narrow enough that an agent cannot misread them, sub-second incremental builds, pinpoint test filtering, and failure output that names the exact `file:line` frame instead of burying it in a log.

> **Status:** `0.1.0`. Both the initial tracer-bullet graph (spec [#16](https://github.com/lanshengzhi/pike/issues/16), tickets #1–#15) and the `pi`-alignment phases ([#21](https://github.com/lanshengzhi/pike/issues/21), phases #22–#28) are implemented. CI runs GCC and Clang 19 Debug, GCC Release, ASan + UBSan, `clang-format`, `clang-tidy`, and mechanical architecture/variant checks. CLI flags and on-disk formats may still change before 1.0.

## Highlights

- **One thread, one reactor.** HTTP/SSE (`libcurl` `CURLM`), child processes (`pipe2` + `pidfd`), timers (`timerfd`), TTY input, and the nested QuickJS bridge all run on a single `epoll` `EventLoop`. No worker pools, mutexes, or condition variables in the core.
- **Exception-free error spine.** Every target compiles with `-fno-exceptions -fno-rtti`; fallible operations return `pike::Result<T>` / `pike::Status` (`std::expected`) carrying a structured `ErrorCode`, optional `retry_after_ms`, and a captured source-location frame chain.
- **Deterministic provider I/O.** An incremental, byte-boundary-invariant SSE parser feeds the Chat Completions decoder. Recorded streams replay through the same parser in the `MockAdapter`, so a production edge case becomes a regression test without live credentials.
- **Built-in tools and five-stage pipeline.** `read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, an embedded QuickJS-ng `codemode` sandbox, and `tool_search` (with `read`, `bash`, `edit`, `write` active by default, matching `pi`). `edit` applies one or more `oldText`/`newText` replacements per call, each matched against the original file and required to be unique and non-overlapping before anything is written. Paths resolve relative to `cwd` with `~` expansion and symlink-aware canonicalization without a default workspace jail, preserving regular-file and inode-identity checks for `read`/`write`/`edit`; read-only tool groups run concurrently, and mutating tools stay in strict request order.
- **MCP on both transports.** `stdio` JSON-RPC servers and Streamable-HTTP servers register their tools as `mcp__<server>__<tool>` with configurable Tool Exposure (`codemode` default, `deferred`, `direct`, `hidden`), resource tools, a POSIX loopback OAuth flow, and a credential store.
- **Durable, branched sessions.** Sessions persist as append-only `pi`-compatible JSONL v3 trees under `<agent-dir>/sessions/--<encoded-cwd>--/<timestamp>_<session-id>.jsonl` with lazy creation, `--no-session` ephemeral mode, and `--continue` / `--session` / `--fork` / `/tree` without leaking sibling branches into the model context.
- **Structured recovery.** Each Prompt Run's Recovery Policy retries transient failures with bounded exponential backoff (honoring `retry_after_ms`). `ContextCompaction` runs LLM summarization on context overflow or when a configured context-window threshold is crossed, replaces only the old prefix, and keeps recent records (including complete tool-call/tool-result pairs).
- **All frontends, one state stream.** All CLI/machine modes (`text`, `json`, `rpc`) and the interactive TUI (`--tui-mode fullscreen` default and `--tui-mode regular` main-screen mode) consume only `SessionCommand` input and a versioned `ReadModel` (`Base` + `Patch`) output. The TUI uses a line-buffered differential renderer (`utf8proc` + `md4c`).
- **Offline verification loop.** A single `doctest` binary covers unit, protocol-replay, PTY, and end-to-end CLI/TUI seams with no API keys or external daemons.

## Requirements

| Requirement | Notes |
| --- | --- |
| Linux | Enforced at configure time (`epoll`, `pidfd`, `timerfd`, POSIX only) |
| magpie | Online inference requires a running gateway with at least one chat model; offline mock and tests do not |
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
# Configure at least one model in magpie and start its app or server:
magpie serve
```

With magpie running, open another terminal:

```bash
# List available models and run pike.
./build/dev/pike --list-models
./build/dev/pike --model provider/model

# Offline sanity check.
PIKE_PROVIDER=mock ./build/dev/pike -p "hello"
```

`pike` with both stdin and stdout attached to terminals starts the TUI. If either stream is redirected, a prompt runs in print mode automatically; without a prompt the CLI prints help instead of blocking a pipeline.

## CLI reference

| Command | Description |
| --- | --- |
| `pike` | Interactive TUI (TTY) or help text (non-TTY) |
| `pike "prompt"` | TUI with the prompt pre-filled, or print mode when a stream is redirected |
| `pike -p, --print "prompt"` | Run one or more prompts, write the final assistant text to stdout, exit |
| `--mode <text\|json\|rpc>` | Output mode: `text` (default), `json` (JSONL event stream), or `rpc` (non-blocking stdin/stdout JSONL RPC) |
| `--model <PATTERN>[:<THINKING>]` | Select model by pattern/ID (supports `provider/id` and optional `:<thinking>`) |
| `--models <PATTERNS>` | Comma-separated model patterns for cycling (supports globs and `:<thinking>`) |
| `--list-models [SEARCH]` | List available chat models (with optional fuzzy search) |
| `--thinking <LEVEL>` | Set thinking level (`off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`) |
| `--export <FILE> [OUTPUT]` | Export a session JSONL file to standalone HTML and exit |
| `--tui-mode <fullscreen\|regular>` | Select Fullscreen Mode (default) or Main-Screen Mode |
| `--theme <PATH>` | Load an extra theme file or directory (repeatable) |
| `--use-theme <NAME>` | Activate a named theme (`system`, `dark`, `light`, or custom theme) |
| `--no-themes` | Disable automatic theme discovery from agent/project theme directories |
| `--offline` | Disable startup network operations (same as `PIKE_OFFLINE=1`) |
| `--verbose` | Force verbose startup (overrides `quietStartup`) |
| `-h, --help` | Help |
| `-v, --version` | Version |
| `-c, --continue` | Continue the most recent session for the current directory |
| `-r, --resume` | Open the interactive session selector (TUI) |
| `--session <PATH\|ID>` | Open a session by file path or full/partial ID |
| `--session-id <ID>` | Use current directory's existing session with ID, or create one with that ID |
| `--session-dir <DIR>` | Override directory for session storage and lookup |
| `--fork <PATH\|ID>` | Fork an existing session into a new session file linked via `parentSession` |
| `--no-session` | Run ephemerally in memory without writing any session file |
| `-n, --name <NAME>` | Set session display name |
| `-t, --tools <LIST>` | Select active tools (allowlist or `+name`/`-name` deltas) |
| `-xt, --exclude-tools <LIST>` | Exclude tools from the active set (comma-separated) |
| `-nbt, --no-builtin-tools` | Disable built-in tools while keeping MCP/dynamic tools |
| `-nt, --no-tools` | Disable all tools |
| `--no-mcp` | Disable MCP server loading and tools |
| `--system-prompt <TEXT\|FILE>` | Override default system prompt with text or file contents |
| `--append-system-prompt <TEXT\|FILE>` | Append text or file contents to the system prompt (repeatable) |
| `-nc, --no-context-files` | Disable `AGENTS.md` / `CLAUDE.md` discovery and loading |
| `--skill <PATH>` / `-ns, --no-skills` | Load extra skill path (repeatable) / disable skills discovery |
| `--prompt-template <PATH>` / `-np, --no-prompt-templates` | Load extra prompt template path (repeatable) / disable discovery |
| `-a, --approve` / `-na, --no-approve` | Trust or ignore project-local `.pike/` files for this run |
| `pike mcp <add\|remove\|list\|login\|logout>` | Manage configured MCP servers and OAuth credentials |
| `--` | End option parsing, so a prompt may start with `-` |

```bash
pike -p "explain the recovery policy"
pike --mode json "list files in src/"
pike --mode rpc
pike -p -c "continue where we left off"
pike -p --session 01948b20 "follow up on that session"
pike -p --fork 01948b20 "try the other approach"
git diff | pike -p "review this change"
pike -p @notes.md @screenshot.png "summarize these attachments"
pike -p "first prompt" "second prompt"
pike --export session.jsonl output.html
```

Print mode runs repeated prompt positionals in order in one session. Piped stdin is prepended to the first prompt, and each `@path` positional attaches a text file or supported image (`png`, `jpeg`, `gif`, `webp`, `bmp`) to that first prompt; in `text` mode the final assistant answer is the only text written to stdout, while `--mode json` streams strict LF-delimited `pi`-canonical JSONL starting with the `session` header. Structured diagnostics and truncation warnings go to stderr.

Exit codes: `0` success, `1` failed prompt run or a final answer truncated at the model's output-token limit, `2` configuration or usage error.

## Interactive TUI

The TUI uses a self-contained line-buffered differential terminal renderer (`utf8proc` + `md4c`, synchronized output `\x1b[?2026h/l`) supporting both Fullscreen Mode (`--tui-mode fullscreen`, default) and Main-Screen Mode (`--tui-mode regular`), themes, keybindings, overlays, and Kitty/iTerm2 inline images (see [ADR-0010](docs/adr/0010-line-buffered-differential-terminal-renderer.md)).

| Slash command | Action |
| --- | --- |
| `/model [pattern]` | Open the model selector or switch the model directly |
| `/thinking [level]` | Open the thinking-level selector or set `off\|minimal\|low\|medium\|high\|xhigh\|max` |
| `/scoped-models` | Manage scoped models for quick cycling (`Ctrl+P` / `Shift+Ctrl+P`) |
| `/settings` | Open the interactive settings overlay (theme, TUI mode, scrollbar, thinking, etc.) |
| `/new` | Start a new session |
| `/resume [path\|id]` | Open the session selector (`Tab` toggles all dirs, `Ctrl+D` deletes) or resume directly |
| `/name [name]` | Show or set the session display name |
| `/session` | Show session ID, name, token/cost statistics, and file path |
| `/tree [entry\|root]` | Navigate the session branch tree (`Shift+L` edits bookmark labels) |
| `/fork [entry]` | Fork the session into a new `.jsonl` file |
| `/clone` | Clone the current session into a new session file |
| `/copy` | Copy the last assistant message to the clipboard (OSC 52 / system clipboard) |
| `/import <path.jsonl>` | Import a JSONL v3 session file |
| `/export [path]` | Export the session to standalone HTML or branch JSONL |
| `/compact [instructions]` | Summarize the active branch through the model, keep recent records, and optionally focus the summary on `instructions` |
| `/trust [action]` | Inspect or update Project Trust for the current workspace |
| `/mcp [subcommand]` | Inspect or control configured MCP servers |
| `/reload` | Reload settings, themes, keybindings, skills, prompts, and context files |
| `/hotkeys` | Show active keybindings (including overrides from `keybindings.json`) |
| `/exit`, `/quit` | Exit |
| `!<command>` | Run a shell command in the workspace and include its output in LLM context |
| `!!<command>` | Run a shell command in the workspace (`excludeFromContext: true`) |

| Key | Action |
| --- | --- |
| `Enter` | Submit the editor, accept the selected completion, or queue a Steering message while a run is active |
| `Alt+Enter` | Queue a Follow-Up message; it is delivered when the run would otherwise settle |
| `Alt+Up` | Restore queued Steering / Follow-Up messages back into the editor |
| `Shift+Tab` | Cycle thinking level |
| `Ctrl+P` / `Shift+Ctrl+P` | Cycle forward / backward through scoped models |
| `Ctrl+O` / `Ctrl+T` | Toggle tool-output expansion / thinking-block visibility |
| `Ctrl+G` | Edit the current prompt in `$VISUAL` / `$EDITOR` / `externalEditor` |
| `Ctrl+J`, `Shift+Enter` | Insert a line break (`Ctrl+J` works on every terminal) |
| `↑` / `↓` | Move between visual lines; on the first/last line they walk input history |
| `Tab` | Open or refresh slash-command / `@path` completion |
| `Esc` | Cancel a completion or selector; interrupt a running turn; clear `!` bash mode; double-press on empty editor runs `doubleEscapeAction` (`tree` / `fork` / `none`) |
| `Ctrl+C` | Copy selection if active (`tui.input.copy`); interrupt a running turn; close an overlay; clear input (undoable via `Ctrl+-`) and press again within 500ms to exit |
| `Ctrl+D` | Exit when the editor is empty, otherwise delete at cursor |
| `Ctrl+Z` | Suspend Pike to the background (`SIGTSTP`) |
| `Ctrl+L` | Clear/redraw the screen (or open the model selector per `keybindings.json`) |
| `Ctrl+U` / `Ctrl+K` / `Ctrl+W` / `Alt+D` | Kill to start of line / end of line / previous word / next word into the kill ring |
| `Ctrl+Y` / `Alt+Y` | Yank most recent kill-ring entry / cycle earlier kill-ring entries after yank |
| `Ctrl+-` | Undo the last editor change |
| `Ctrl+]` / `Ctrl+Alt+]` | Jump forward / backward to the next typed character |
| `Ctrl+PageUp` / `Ctrl+PageDown` | Page up / down within a tall prompt (`PageUp` / `PageDown` in regular mode) |
| `←` `→`, `Alt+B`/`Alt+F`, `Home`, `End`, `Backspace`, `Delete` | UTF-8 aware character and word cursor editing |
| `Shift+Ctrl+F`, `Ctrl+Up` / `Ctrl+Down` | Open fullscreen transcript search (`Enter` / `Shift+Enter` or `Ctrl+G` / `Shift+Ctrl+G` next/prev) and jump between user prompts |

The editor is multi-line and scrolls with the caret, so long prompts stay editable inside a fixed bottom region. When idle, `Enter` submits the whole buffer; `Ctrl+J` (and `Shift+Enter` on terminals that report it) inserts a line break instead. While a run is active, `Enter` queues a Steering message and `Alt+Enter` queues a Follow-Up message; queued messages appear above the editor and can be restored into the editor with `Alt+Up`. Keybindings are customizable via `<agent-dir>/keybindings.json` and inspectable with `/hotkeys`.

### Input history and completion

Submitted prompts are kept in process memory (and seeded with recent persisted user prompts): `↑` on the first line recalls the previous prompt, `↓` on the last line walks back to the draft you were typing (dedicated `historyPrevious`/`historyNext` bindings are also configurable). Blank and adjacent duplicate entries are deduplicated.

Typing `/` at the start of the editor lists built-in and resource slash commands; typing `@` anywhere lists workspace files (including quoted `@"path with spaces"` tokens). Both use fuzzy scoring and the inline selector (`autocompleteMaxVisible`, `↑`/`↓` or `PageUp`/`PageDown` to navigate, `Enter` to accept, `Esc` to cancel). Accepting only edits the prompt, so a stray `Enter` never starts a run. File completion walks at most 2000 entries, 8 levels deep and 50 results, never follows directory symlinks, and skips `.git` and `node_modules`, so it stays inside the workspace. A uniquely typed command closes the list and leaves `Enter` to submit.

## Configuration

### Compaction

`CompactionConfig` (reachable from `SessionCoordinator::Config::compaction`) controls context compaction:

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

### Model Gateway (`magpie`)

pike discovers `magpie` on `127.0.0.1:3425`, using the port in
`$XDG_CONFIG_HOME/magpie/settings.json` when configured. It verifies
`/api/hello` (for `magpie`) and reads the chat models and their capabilities
from `/v1/models` when the process starts. Set `PIKE_MODEL` (or `--model`) to
select an available model; otherwise the first model is selected. The TUI
`/model` selector uses that startup catalog. Restart pike after changing
gateway models. Pike uses the highest recognized reasoning level as a ceiling;
it does not check whether intermediate levels appear in the model's advertised
list.

`PIKE_GATEWAY_URL` (alias: `PIKE_MAGPIE_URL`) overrides the gateway origin
(without `/v1`). For a gateway requiring authentication, set
`PIKE_GATEWAY_KEY` (alias: `PIKE_MAGPIE_KEY`). The default local `magpie` key
is `magpie-pike`; pike sends its session ID to the gateway for routing
affinity. The offline `PIKE_PROVIDER=mock` remains available for tests.

### `mcp.json`

Location: `<agent-dir>/mcp.json` (default `~/.pike/agent/mcp.json`), merged
with trusted `<cwd>/.pike/mcp.json` (gated by Project Trust), or an explicit
path in `PIKE_MCP_CONFIG` (a missing explicit path is an error). Every server
name must match `[A-Za-z0-9_-]{1,64}` and be unique. String values support
`${VAR}` and `${VAR:-default}` environment expansion.

```json
{
  "mcpServers": {
    "files": {
      "command": "/usr/local/bin/mcp-files",
      "args": ["--root", "."],
      "exposure": "codemode"
    },
    "remote": {
      "url": "https://example.com/mcp",
      "exposure": "deferred"
    },
    "oauth": {
      "url": "https://example.com/protected-mcp",
      "oauth": {
        "clientId": "pike-cli",
        "authorizationEndpoint": "https://example.com/oauth/authorize",
        "tokenEndpoint": "https://example.com/oauth/token",
        "scope": "mcp:tools"
      }
    }
  }
}
```

- `stdio` servers require `command` (and no `url`/`oauth`); Streamable-HTTP servers require an `http(s)` `url` (and no `command`).
- Tool Exposure defaults to `codemode` (`codemode`, `codemode-deferred`, `deferred`, `direct`, `hidden`) and can be overridden per tool via `toolExposure` or per project via trusted `.pike/mcp.json` override entries.
- Optional stdio-only `recordPath`: record every client-to-server JSON-RPC frame to a JSONL file as one `{"ts":<ms since session start>,"msg":"<frame>"}` line per message for offline replay (the stdio counterpart of `PIKE_TRACE`).
- OAuth uses an ephemeral loopback listener at `http://127.0.0.1:<port>/callback`; the frontend surfaces the authorization URL. Tokens are refreshed as needed and stored in `<agent-dir>/mcp-credentials.json` (`PIKE_MCP_CREDENTIALS`) with owner-only permissions.
- Discovered tools are registered as `mcp__<server>__<tool>` (and can be managed with `pike mcp <add|remove|list|login|logout>` or `/mcp`).

### Environment variables

| Variable | Purpose |
| --- | --- |
| `PIKE_PROVIDER` | `magpie` (default) or `mock` |
| `PIKE_MODEL` | Default gateway model ID |
| `PIKE_GATEWAY_URL`, `PIKE_MAGPIE_URL` | Gateway origin override, without `/v1` |
| `PIKE_GATEWAY_KEY`, `PIKE_MAGPIE_KEY` | Gateway key (default local `magpie` key: `magpie-pike`) |
| `PIKE_OFFLINE` | Disable startup network operations (`1`/`true`/`yes`, same as `--offline`) |
| `PIKE_CACHE_RETENTION` | Prompt cache retention hint (`none`, `short`, `long`) |
| `PIKE_WORKSPACE` | Working directory override for tools (default: current directory) |
| `PIKE_AGENT_DIR` | Agent Directory root (default: `~/.pike/agent`) |
| `PIKE_SESSION_DIR` | Explicit session storage directory override |
| `PIKE_MCP_CONFIG` | Explicit `mcp.json` path |
| `PIKE_MCP_CREDENTIALS` | MCP credential store path (default: `<agent-dir>/mcp-credentials.json`) |
| `PIKE_TRACE` | Record provider HTTP/SSE traffic to a replayable file |
| `PIKE_NOTIFY` | TUI turn-completion notification mode (`auto`, `bel`, `osc9`, `off`) |
| `PIKE_KEEP_AWAKE` | Inhibit Linux idle sleep during active TUI turns via `systemd-inhibit` (`0`/`false`/`off` disables) |
| `PIKE_PROGRAM_STATUS` | Override OSC 7501 program-status reporting (`1` force enable, `0` force disable, unset auto-detect) |
| `PIKE_RECOVERY_MAX_RETRIES` | Print mode: retry budget after the first attempt (default `4`; `0` disables retries) |
| `PIKE_MOCK_SSE` | Replay one recorded `.sse` file |
| `PIKE_MOCK_SSE_DIR` | Replay `turn-0.sse`, `turn-1.sse`, … as successive model turns |
| `PIKE_MOCK_ERROR` | Script a terminal failure, e.g. `RateLimited:slow down` |
| `PIKE_MOCK_CAPTURE_DIR` | Write every mock request to `request-<n>.json` for assertions |
| `PIKE_BUILD_DIR`, `PIKE_BUILD_TYPE` | Build directory and type used by `scripts/check.sh` |

### Files and paths

| Path | Contents |
| --- | --- |
| `~/.pike/agent/settings.json` | User settings (`camelCase`; merged with trusted `.pike/settings.json`, see [docs/settings.md](docs/settings.md)) |
| `~/.pike/agent/trust.json` | Saved Project Trust decisions |
| `~/.pike/agent/mcp.json` | MCP server definitions (merged with trusted `.pike/mcp.json`) |
| `~/.pike/agent/mcp-credentials.json` | OAuth tokens for MCP servers |
| `~/.pike/agent/sessions/--<encoded-cwd>--/*.jsonl` | `pi` JSONL v3 session files |
| `~/.pike/agent/{keybindings.json,themes/,skills/,prompts/}` | Keybindings ([docs/keybindings.md](docs/keybindings.md)), custom themes ([docs/themes.md](docs/themes.md)), Skills, and Prompt Templates |
| `$XDG_CACHE_HOME/pike-fetchcontent/` | Shared FetchContent downloads and source checkouts; build outputs are local |
| `build/dev/` | Default local build tree (`pike`, `pike_tests`, fixture servers) |

`XDG_*` variables fall back to `~/.config`, `~/.local/share`, `~/.local/state`, and `~/.cache`.

## Architecture

pike is a strict acyclic DAG (see [docs/module-dependencies.md](docs/module-dependencies.md)). The Headless Core knows nothing about terminals, and the frontends touch session state only through commands and the Read Model.

| Target | Responsibility |
| --- | --- |
| `pike_support` | `Result<T>` / `Status` error spine, `epoll` `EventLoop`, timers, subprocesses, `libcurl` multi-socket transport, image utilities |
| `pike_config` | Agent Directory paths, `settings.json`, Project Trust, Context Files, Skills, Prompt Templates, resource loader |
| `pike_ai` | Product-neutral inference types, SSE parser, Model Gateway client (`magpie`), model resolver, mock adapter, trace recorder |
| `pike_tools` | Five-stage Tool Pipeline, built-in tools (`read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, `codemode`, `tool_search`), QuickJS sandbox, MCP clients and OAuth |
| `pike_session` | Conversation records, branched history, context compiler, prompt run, recovery and compaction, JSONL v3 journal, session coordinator, Read Model |
| `pike_frontend_runtime` | Compiled RAII composition root wiring `pike_ai` and `pike_tools` into `SessionCoordinator::Open` |
| `pike_frontend_cli` | Argument parsing, `--list-models`, `mcp` subcommand, print (`text`/`json`) and `rpc` modes |
| `pike_frontend_tui` | Line-buffered differential terminal renderer (`utf8proc` + `md4c`), fullscreen & main-screen modes, themes, keybindings, inline images, multi-line editor, completion, overlays, and slash commands |
| `pike` | Composition root and entry point |
| `pike_tests` | Single `doctest` binary spanning unit, protocol replay, PTY, and E2E seams |

Invariants enforced by the build and `scripts/check_architecture_rules.py`:

- All targets compile with `-fno-exceptions -fno-rtti` and strict warnings with `-Werror` (`-Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Wnon-virtual-dtor -Woverloaded-virtual -Wnull-dereference -Wformat=2 -Werror`).
- Private third-party headers (`libcurl`, `glaze`, `quickjs`, `md4c`, `utf8proc`) stay confined to `.cpp` translation units via a public-header allowlist on `include/`.
- `pike_support` → `pike_config` / `pike_ai` → `pike_tools` → `pike_session` → `pike_frontend_runtime` → `pike_frontend_cli` / `pike_frontend_tui`; lower layers never depend on higher ones, and the core never links a terminal UI library or frontend.
- `CMakeLists.txt` runs an automated boundary check at configure time and writes the verified target graph to `build/dev/pike_target_graph.txt`.

Read [GLOSSARY.md](GLOSSARY.md) for the domain vocabulary and [docs/adr/](docs/adr/) for the decisions behind the reactor, dependency strategy, JSONL v3 sessions, differential renderer, model gateway, and single read model.

### Run lifecycle and message queue

One `SubmitPrompt` admitted from an idle session starts one **Prompt Run** that owns the model loop, its tool batches, structured recovery, and compaction. The Read Model's `queued_prompts` disambiguates two endings:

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
./scripts/check.sh                        # Full verification gate: lint/format/architecture/variant checks + build + full suite
./scripts/check.sh "*SseParser*"          # Fast targeted loop: incremental build + matching doctest cases only
./scripts/check.sh "*Session*" "*chunk*"  # Filter by test case and subcase pattern
./build/dev/pike_tests -tc="*Result*"     # Direct binary for sub-10ms iteration
./build/dev/pike_tests --list-test-cases  # Discover case names
```

`check.sh` configures the build if needed, builds quietly, runs tests, and prints only a summary on success or the filtered diagnostic chain on failure. Passing no arguments runs the complete verification gate (variant-visitor, architecture-rule, and `clang-format` checks plus the full test suite); passing test-filter arguments skips full-repo lint sweeps for sub-second iteration. Use `PIKE_BUILD_DIR` and `PIKE_BUILD_TYPE` to target another tree.

Sanitizer coverage: configure a separate tree with `-DPIKE_SANITIZE_ADDRESS=ON -DPIKE_SANITIZE_UNDEFINED=ON` (both default OFF) and run the same loop in it — every target, including the test binary, then compiles and links with ASan and UBSan, and any finding aborts the run instead of passing unseen:

```bash
cmake -S . -B build/sanitize -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DPIKE_SANITIZE_ADDRESS=ON -DPIKE_SANITIZE_UNDEFINED=ON
PIKE_BUILD_DIR=build/sanitize ./scripts/check.sh
```

The suite is fully offline. It uses the mock adapter, recorded SSE fixtures, real POSIX pipes/processes, loopback sockets, a headless PTY, and deterministic fake MCP servers (`pike_fake_mcp_server`, `pike_fake_mcp_http_server`). CI runs GCC and Clang 19 Debug (three runs in a row as a flake sentinel, plus a cold-cache GCC leg), GCC Release, ASan + UBSan on GCC, `clang-format`, `clang-tidy`, and architecture/variant checks.

Live magpie gateway checks are separate and optional: they may spend real quota and are never part of `check.sh`. Use print mode with a temporary `PIKE_SESSION_DIR` (or `--no-session`) and workspace to exercise real streaming, tools, resume, and compaction without touching normal sessions; set a gateway key if the gateway requires one.

Record a live stream and turn it into a fixture:

```bash
# with magpie running and a model configured
PIKE_TRACE=/tmp/session.sse ./build/dev/pike -p "diagnose this"
PIKE_PROVIDER=mock PIKE_MOCK_SSE=/tmp/session.sse \
  ./build/dev/pike -p "replay"
```

Credential headers are redacted in traces (`Authorization`, `Proxy-Authorization`, `X-Api-Key`, and the cookie family). Each traced request gets its own file — request 0 uses `<path>`, request N uses `<path>.reqN` — so concurrent response streams never interleave and every file replays standalone.

### Repository layout

```text
src/app/               entry point
src/support/           reactor, drivers, Result diagnostics, image utilities
src/config/            Agent Directory, settings, Project Trust, context files, skills, prompts
src/ai/                SSE parsing, adapters, catalog, tracing
src/tools/             tool pipeline, built-ins, codemode, MCP
src/session/           records, history, compiler, journal, coordinator
src/frontend/          FrontendRuntime composition root
src/frontend/cli/      CLI parsing, print/json/rpc modes, mcp subcommand
src/frontend/tui/      terminal input/renderer, editor, history, completion, TUI app
include/pike/          public headers, mirrored by layer
tests/                 doctest suites, fixtures, fake MCP servers
cmake/                 compiler options, dependencies, boundary check
spec/                  pinned upstream pi Spec Snapshots and Parity Manifests
scripts/               verification loop, parity/architecture/variant/format/tidy checks
docs/                  ADRs, settings reference, module map, alignment roadmap, and agent-facing docs
```

## Documentation

- [AGENTS.md](AGENTS.md) — operational playbook: verification commands, engineering rules, layering.
- [GLOSSARY.md](GLOSSARY.md) — authoritative domain vocabulary.
- [docs/settings.md](docs/settings.md) — `settings.json` field reference (anchored to `pi v1.6.0`).
- [docs/keybindings.md](docs/keybindings.md) — `keybindings.json` action reference (anchored to `pi v1.6.0`).
- [docs/themes.md](docs/themes.md) — `theme.json` schema and color token reference (anchored to `pi v1.6.0`).
- [docs/module-dependencies.md](docs/module-dependencies.md) — CMake layer map and protocol boundaries.
- [docs/pi-alignment-roadmap.md](docs/pi-alignment-roadmap.md) — `pi`-alignment boundaries and phased migration plan ([#21](https://github.com/lanshengzhi/pike/issues/21)).
- [Agentic Ergonomics standard](docs/agents/agentic-ergonomics.md) — six dimensions, review evidence, lifecycle gates.
- [docs/adr/](docs/adr/) — architecture decision records.
- [docs/agents/](docs/agents/) — issue tracker, triage conventions, and the ergonomics standard.
- [Spec issue #16](https://github.com/lanshengzhi/pike/issues/16) — historical clean-slate architecture spec and tracer-bullet graph.

## Limitations and non-goals

- **Linux only.** Windows and macOS are out of scope; the core targets `epoll` and POSIX primitives directly.
- **No packaging.** No `install` rules, containers, or release artifacts yet.
- **Startup model snapshot.** `/model` uses the gateway's catalog as it stood when pike started; restart after changing available models.
- **Proactive compaction needs model metadata.** Model Runtime populates `context_window_tokens` when the gateway catalog supplies a window for the selected model; unknown windows fall back to `ContextLengthExceeded` recovery. `reserve_tokens`, `keep_recent_tokens`, and the token estimator remain configurable through `CompactionConfig`.
- **Process-local input history.** `↑`/`↓` walk the prompts submitted in the current process; history is not persisted across restarts.
- **No subagents or in-process TypeScript runtime.** Tools are the nine built-ins (`read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, `codemode`, `tool_search`) plus configured MCP servers; extensibility uses `--mode rpc`, MCP, Skills, Prompt Templates, Themes, and Codemode.

## License

This repository does not contain a `LICENSE` file yet. Add one before distributing or accepting external contributions.
