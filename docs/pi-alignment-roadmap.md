# Pike ↔ pi Alignment Roadmap

This document translates the architectural baseline in [ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md) through [ADR-0012](./adr/0012-reactor-native-async-core-and-scoped-nested-pump.md) into a dependency-ordered migration plan.

## Baseline and Boundaries

Pike targets full external behavioral and format parity with `pi` (`/home/lansy/Work/github/pi`), preserving Pike's Linux-only, single-threaded C++23 (`-fno-exceptions -fno-rtti`) core and strict `SessionCommand` / `ReadModel` layering ([ADR-0004](./adr/0004-three-stage-message-model-and-single-read-model.md), [ADR-0005](./adr/0005-agentic-ergonomics.md), [ADR-0007](./adr/0007-cancellation-first-class-terminal-outcome.md)).

### Binding architectural decisions

| Decision | ADR | Status / Change |
| --- | --- | --- |
| External `pi` parity, independent namespace (`~/.pike/agent`, `.pike/`), unconfined file tools, Project Trust, no in-process TS runtime | [ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md) | Accepted |
| `pi` JSONL v3 as sole authoritative session format (retiring SQLite WAL) | [ADR-0009](./adr/0009-pi-jsonl-v3-session-format.md) | Accepted |
| Line-buffered differential terminal renderer (`fullscreen` default + `regular` main-screen, themes, keybindings, inline images; retiring FTXUI) | [ADR-0010](./adr/0010-line-buffered-differential-terminal-renderer.md) | Supersedes [ADR-0003](./adr/0003-ftxui-dom-with-main-screen-scrollback-flow.md) |
| Generalized local Model Gateway contract (default `magpie` discovery + multimodal, signatures, `xhigh`/`max`, cache/cost, rich catalog) | [ADR-0011](./adr/0011-local-model-gateway-contract.md) | Supersedes [ADR-0006](./adr/0006-magpie-inference-gateway.md) |
| Reactor-native async core (`pike_ai`, `pike_tools`, `pike_session`); `EventLoop::RunUntil` confined to QuickJS bridge and top-level drivers | [ADR-0012](./adr/0012-reactor-native-async-core-and-scoped-nested-pump.md) | Refines [ADR-0001](./adr/0001-single-threaded-epoll-reactor-and-nested-pump.md) |

### Explicit exclusions (non-goals)

1. **In-process provider authentication and upstream routing** (`/login`, `/logout`, `auth.json`, `models.json`, `pike auth`, custom provider adapters, virtual-model routers) — owned by the local Model Gateway ([ADR-0011](./adr/0011-local-model-gateway-contract.md)).
2. **In-process Node.js / TypeScript extensibility** (`extensions/*.ts`, npm-installed Pi Packages `install`/`remove`/`update`, in-process TS SDK `createAgentSession`, `-e`/`--extension`) — excluded by the self-contained C++23 binary boundary ([ADR-0002](./adr/0002-self-contained-dependencies-and-embedded-quickjs.md), [ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md)). Replaced by `--mode rpc`, MCP, Skills, Prompt Templates, Themes, and Codemode.
3. **Host-service features coupled to `pi.dev` or Windows** (`/share`, `/bug`, `powershell` tool, Windows/macOS portability).

### Directory and environment mapping (100% `pi` file formats)

| Concept | `pi` | `pike` |
| --- | --- | --- |
| Agent Directory | `~/.pi/agent` (`PI_CODING_AGENT_DIR`) | `~/.pike/agent` (`PIKE_AGENT_DIR`) |
| Project directory | `.pi/` | `.pike/` (plus `.agents/skills`) |
| Sessions directory | `<agent-dir>/sessions/--<cwd>--/*.jsonl` (`PI_CODING_AGENT_SESSION_DIR`) | `<agent-dir>/sessions/--<cwd>--/*.jsonl` (`PIKE_SESSION_DIR`) |
| Process markers | `AI_AGENT=pi`, `PI_CODING_AGENT=true` | `AI_AGENT=pike`, `PIKE_CODING_AGENT=true` |
| Shell tool session env | `PI_SESSION_ID`, `PI_SESSION_FILE`, `PI_PROVIDER`, `PI_MODEL`, `PI_REASONING_LEVEL` | `PIKE_SESSION_ID`, `PIKE_SESSION_FILE`, `PIKE_PROVIDER`, `PIKE_MODEL`, `PIKE_REASONING_LEVEL` |
| Terminal / process env | `PI_OFFLINE`, `PI_CACHE_RETENTION`, `PI_IMAGE_PROTOCOL`, `PI_TRUE_COLOR`, `PI_HYPERLINKS`, `PI_CLIPBOARD_OSC52`, `PI_HARDWARE_CURSOR`, `PI_CLEAR_ON_SHRINK`, `PI_TUI_ESC_TIMEOUT` | `PIKE_OFFLINE`, `PIKE_CACHE_RETENTION`, `PIKE_IMAGE_PROTOCOL`, `PIKE_TRUE_COLOR`, `PIKE_HYPERLINKS`, `PIKE_CLIPBOARD_OSC52`, `PIKE_HARDWARE_CURSOR`, `PIKE_CLEAR_ON_SHRINK`, `PIKE_TUI_ESC_TIMEOUT` |
| Gateway config | N/A (direct providers) | `PIKE_GATEWAY_URL` / `PIKE_GATEWAY_KEY` (aliases: `PIKE_MAGPIE_URL` / `PIKE_MAGPIE_KEY`, auto-discovers local `magpie`) |

---

## Phased Migration Plan

Tracked under parent spec `#21` (`#22`–`#28`). Phases are ordered by architectural dependency so each phase lands cleanly, keeps `./scripts/check.sh` green, and unlocks the next phase without throwaway code.

### Phase 1 — Reactor-Native Async Core and Uniform Cancellation ([ADR-0012](./adr/0012-reactor-native-async-core-and-scoped-nested-pump.md), `#22`)

**Why first:** Unblocks Codemode calling MCP tools (Phase 5), concurrent RPC commands during streaming (Phase 6), and deterministic cancellation across every operation.

- Refactor `ProviderAdapter::Stream`, `ToolPipeline`, `DynamicTool`, `McpPeer`, `McpStdioClient`, `McpHttpClient`, `PromptRun`, and `SessionCoordinator::Submit` to reactor-native non-blocking operations driven by the top-level `EventLoop`.
- Restrict `EventLoop::RunUntil` exclusively to `CodemodeSandbox` (JS host bridge) and top-level drivers (`PrintMode`, one-shot CLI subcommands, test harnesses).
- Wire unified cancellation handles so `Interrupt` / `ToolPipeline::CancelActive()` immediately aborts gateway streams, `bash` subprocesses, QuickJS execution (including in-flight nested host calls), and direct MCP requests.
- Add mechanical guard in `scripts/check_architecture_rules.py` banning `RunUntil` in `src/ai/`, `src/session/`, and `src/tools/` (except `CodemodeSandbox.cpp`).

### Phase 2 — Local Model Gateway Contract Upgrade ([ADR-0011](./adr/0011-local-model-gateway-contract.md), `#23`)

**Why second:** Extends `pike_ai` types before JSONL v3 serialization (Phase 3) and multimodal tools/Codemode (Phase 5) depend on them.

- Generalize gateway discovery/config (`PIKE_GATEWAY_URL`, `PIKE_GATEWAY_KEY`, settings fields, default `magpie` auto-discovery).
- Extend `ModelMessage` and `InferenceRequest` with `ImageBlock` (base64 + MIME type) and opaque `ThinkingBlock::signature` / `TextBlock::signature`.
- Preserve full `ThinkingLevel` (`off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`) without collapsing `xhigh`/`max` into `high`.
- Extend `TokenUsage` with `cacheRead`, `cacheWrite`, `cacheWrite1h`, `reasoning`, `totalTokens`, and optional `cost`; support `PIKE_CACHE_RETENTION`.
- Extend `ModelInfo` with display `name`, gateway `provider`/group, `input_modalities`, `reasoning_levels`, `context_window`, `max_output_tokens`, pricing/cache metadata, and optional non-LLM model entries (classifier/image).
- Expand `MockAdapter` and `.sse` fixtures to cover multimodal requests, signature round-trips, `xhigh`/`max`, and cache/cost accounting offline.

### Phase 3 — `pi` JSONL v3 Session Persistence ([ADR-0009](./adr/0009-pi-jsonl-v3-session-format.md), `#24`)

**Why third:** Establishes the canonical session storage format and tree/entry model needed by `/tree`, `/fork`, `/clone`, `/name`, `/import`, `/export`, `codemode` `store()`, and RPC `sessionFile`.

- Implement `pi` JSONL v3 `JournalWriter` and `SessionDirectory` under `<agent-dir>/sessions/--<encoded-cwd>--/<timestamp>_<session-id>.jsonl` (preserving lazy creation on first commit).
- Support all v3 entries (`session` header with `parentSession`, `message` with incremental `system` prompt/tool deltas and `assistant` `stopReason` / `errorMessage`, `model_change`, `thinking_level_change`, `usage`, `compaction` with `systemMessage`, `context_edit`, `branch_summary`, `label`, `session_info`, `custom`, `custom_message`) and lossless pass-through of unknown entries.
- Update `ConversationHistory` and `ContextCompiler` to project `system` deltas, `context_edit`, `custom_message`, and `bashExecution` (`excludeFromContext`) matching `pi`'s `buildSessionContext()`.
- Align session lifecycle commands and CLI flags: `-c/--continue`, `-r/--resume`, `--session <path|id>`, `--session-id <id>`, `--session-dir <dir>`, `--fork <path|id>`, `--no-session`, `-n/--name`, `/new`, `/resume`, `/name`, `/session`, `/tree`, `/fork`, `/clone`, `/import`, `/export` (HTML and JSONL).
- Retire `pike_sqlite3` from `CMakeLists.txt`, `cmake/Dependencies.cmake`, `docs/module-dependencies.md`, `scripts/check_architecture_rules.py`, and [ADR-0002](./adr/0002-self-contained-dependencies-and-embedded-quickjs.md).

### Phase 4 — Configuration, Project Trust, Context Files, and Resources ([ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md), `#25`)

**Replaces closed `#18`:** Pre-alignment issue `#18` (XDG/snake_case/no-trust) was closed cleanly without historical carryover; this phase (`#25`) is the canonical spec.

- Introduce a dedicated configuration/resource layer below `pike_session` (updated in `docs/module-dependencies.md` and `scripts/check_architecture_rules.py`) owning the single Agent Directory definition (`~/.pike/agent`, `PIKE_AGENT_DIR`) and `.pike/` project discovery.
- Implement `pi`-compatible `settings.json` (camelCase schema, user + trusted project merge, unknown-key tolerance).
- Implement **Project Trust** (`<agent-dir>/trust.json`, `defaultProjectTrust`, `--approve` / `-a`, `--no-approve` / `-na`, `/trust`), gating `.pike/settings.json`, `.pike/mcp.json`, `.pike/skills`, `.pike/prompts`, `.pike/themes`, `.pike/SYSTEM.md`, `.pike/APPEND_SYSTEM.md`, and project `.agents/skills` (while reading `sessionDir` before trust and always loading Context Files unless `-nc`/`--no-context-files`).
- Implement Context File discovery (`AGENTS.override.md`, `AGENTS.md`, `AGENTS.MD`, `CLAUDE.md`, `CLAUDE.MD` in `<agent-dir>` and ancestor directories) plus `SYSTEM.md`, `APPEND_SYSTEM.md`, `--system-prompt`, and `--append-system-prompt`.
- Implement **Skills** (`SKILL.md` discovery in `<agent-dir>/skills`, `.pike/skills`, `.agents/skills`, `--skill`, `-ns`/`--no-skills`) and **Prompt Templates** (`prompts/*.md`, `--prompt-template`, `-np`/`--no-prompt-templates`).
- Wire `/reload` as a `SessionCommand` re-resolving settings, Context Files, Skills, Prompt Templates, MCP servers, keybindings, and themes, reflected in the Read Model.

### Phase 5 — Built-In Tools, Codemode, and MCP Parity ([ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md), [ADR-0012](./adr/0012-reactor-native-async-core-and-scoped-nested-pump.md), `#26`)

- Retire default `workspace_root` confinement in `ToolPipeline::Authorize`; resolve relative paths against `cwd` and expand `~` while preserving regular-file checks.
- Align built-in tools:
  - `read`: add supported image reading returning `ImageBlock` (with resize hints / MIME detection).
  - `bash`: rename timeout parameter to `timeout` (seconds, matching `pi`), inject `PIKE_*` session environment variables, align `!` (in-context `bashExecution`) vs `!!` (`excludeFromContext: true`) semantics.
  - Add built-in `grep`, `find`, and `ls` tools matching `pi` schemas and truncation rules.
- Implement active vs. registered tool separation in `ToolPipeline` with `pi` defaults (`read`, `bash`, `edit`, `write`), `--tools` / `-t` (allowlist and `+name`/`-name` deltas), `--exclude-tools` / `-xt`, `--no-builtin-tools` / `-nbt`, `--no-tools` / `-nt`, `defaultTools`, and `tool_search` (persisting newly declared tools via `system` delta messages).
- Migrate `mcp.json` to `pi`'s `{"mcpServers": {...}}` schema (camelCase, `${ENV}` expansion, user + trusted project merge including override-only entries), Tool Exposure (`codemode` default, `deferred`, `direct`, `hidden`), MCP resource tools (`list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource`), `--no-mcp`, `pike mcp <add|remove|list|login|logout>`, and `/mcp`.
- Upgrade `codemode` to full `pi` parity: raw JavaScript source input with leading `// @options: {...}`, `tools.*` invoking both built-in and MCP tools concurrently via reactor-native ops, `text()`, `image()`, `console`, `store()`/`load()` persisted as `codemode-store` JSONL custom entries, `ALL_TOOLS` / `searchTools()` / `describeTool()` / `describeNamespace()`, `codemode.mode` (`on`/`only`) and `codemode.inlineBudget`, and optional `models.*` forwarding when the gateway exposes classifier/image models.

### Phase 6 — Machine Modes (`--mode json` & `--mode rpc`) and Full CLI Parity ([ADR-0008](./adr/0008-pi-external-parity-and-runtime-boundaries.md), [ADR-0012](./adr/0012-reactor-native-async-core-and-scoped-nested-pump.md), `#27`)

- Align remaining CLI flags and model selectors: `--model <pattern>[:<thinking>]`, `--models <patterns>`, `--list-models [search]`, `--thinking <level>`, `-p/--print`, `--mode text|json|rpc`, `--export <input> [output]`, `--offline`, `--verbose`, `@path` (text and images), and `--`; retire legacy `pike models` / `pike sessions` subcommands.
- Implement `--mode json`: strict LF-delimited JSONL session header + `pi`-canonical lifecycle, message, tool execution, queue, and state events projected directly from `ReadModel` without breaking `ADR-0004` layering.
- Implement `--mode rpc`: non-blocking stdin/stdout JSONL protocol on the single-threaded `EventLoop`, supporting `prompt` (with `images`), `steer`, `follow_up`, `abort`, `clear_queue`, `new_session`, `get_state`, `get_messages`, `set_model`, `cycle_model`, `set_thinking_level`, `cycle_thinking_level`, `compact`, `set_auto_compaction`, `set_steering_mode`, `set_follow_up_mode`, `bash`, `abort_bash`, `switch_session`, `fork`, `get_fork_messages`, `get_last_assistant_text`, `set_session_name`, `get_session_stats`, `get_commands`, and `export_html`.

### Phase 7 — Line-Buffered Differential TUI, Themes, Keybindings, and Inline Images ([ADR-0010](./adr/0010-line-buffered-differential-terminal-renderer.md), `#28`)

- Replace `TerminalRenderer` / FTXUI in `pike_frontend_tui` with the exception-free line-buffered differential renderer (`utf8proc` + `md4c`, synchronized output `\x1b[?2026h/l`).
- Implement both `--tui-mode fullscreen` (default alt-screen with scrollable viewport, scrollbar, mouse wheel, copy-on-select, exit output) and `--tui-mode regular` (main-screen scrollback with clear-and-replay on session/branch switch, `Ctrl+O`/`Ctrl+T`, and `SIGWINCH`).
- Implement `pi`-compatible themes (`system` OSC 10/11/4, `dark`, `light`, custom `themes/*.json`, `--theme`, `--use-theme`, `--no-themes`), `keybindings.json` + `/hotkeys`, inline Kitty/iTerm2 images with overlay clipping, OSC 8 hyperlinks, and OSC 52 clipboard.
- Align full interactive UX and slash commands: `/new`, `/resume` (with `Tab` cross-directory toggle and `Ctrl+D` delete), `/model`, `/thinking` + `Shift+Tab`, `/scoped-models`, `/settings`, `/tree`, `/fork`, `/clone`, `/name`, `/session`, `/compact`, `/copy`, `/export`, `/import`, `/trust`, `/mcp`, `/reload`, `/hotkeys`, `/quit`, `Alt+Up` queue restoration, `Ctrl+O`/`Ctrl+T` folding, external editor (`$VISUAL`/`$EDITOR`/`externalEditor`), and footer context/token/cost display.
- Retire `FTXUI` from `CMakeLists.txt`, `cmake/Dependencies.cmake`, `docs/module-dependencies.md`, `scripts/check_architecture_rules.py`, and [ADR-0002](./adr/0002-self-contained-dependencies-and-embedded-quickjs.md).

## Verification Discipline

Every phase follows [AGENTS.md](../AGENTS.md) and [Agentic Ergonomics](./agents/agentic-ergonomics.md):

- Incremental slices stay small, independently buildable, and verified with `./scripts/check.sh`.
- Offline deterministic tests (`MockAdapter`, recorded `.sse` fixtures, fake MCP servers, temporary Agent Directories, headless PTY tests) cover every new contract with selectable test names.
- Whenever a phase adds or removes a CMake module or dependency (`pike_sqlite3`, new config/context library, `FTXUI`), update `docs/module-dependencies.md` and `scripts/check_architecture_rules.py` in the same commit.
