# Pike Headless Runtime Seams & Architectural Invariants

- **Ticket**: `lanshengzhi/pike#128` (under Wayfinder map `#125`: *Make Pike the best-fit T3 Code provider*)
- **Audited commit**: `ba40415` on `main`
- **Primary sources**: Direct code audit of `/home/lansy/Work/github/coding-agent/pike` (`include/pike/`, `src/`), [`GLOSSARY.md`](../../GLOSSARY.md), [`docs/rpc.md`](../rpc.md), [`docs/adr/0001-opt-in-daemon-routing.md`](../adr/0001-opt-in-daemon-routing.md), and [`docs/adr/0002-codemode-parity-boundaries.md`](../adr/0002-codemode-parity-boundaries.md).
- **Terminology note**: Per `GLOSSARY.md`, **Provider Adapter**, **Provider Preset**, and **Provider Credential Store** refer to upstream LLM vendors inside Pike; external hosts (such as T3 Code) sit above Pike's **Headless Core** and **Session Channel**.

---

## Executive Summary

Pike's **Headless Core** already has unusually clean, host-neutral, single-threaded reactor abstractions:
1. **`SessionChannel`** is a single RAII composition root owning the `EventLoop` (or sharing one via `OpenOnLoop`), `HttpClient`, `ModelRuntime`, `OffloadPool`, `ToolPipeline`, `SessionMcpAttachment`, and `SessionCoordinator` in a fixed acyclic destruction order.
2. **`SessionCoordinator` + `ReadModel`** enforce strict unidirectional control (`SessionCommand` in → versioned `ReadModelBase` + ordered `ReadModelPatch` out) with split quiescence (`turn_settled()` vs `quiescent()`), structured `RecoveryPolicy`, `Prompt Queue` (`Steering Message` / `Follow-Up Message`), and explicit `RunOutcome` (`completed | aborted | error`).
3. **`ContextCompiler` + `Session Genesis` + `Cache Plan`** enforce strict prefix monotonicity across all four LLM wire protocols, keeping per-run `<cwd>` outside the frozen prefix in `InferenceRequest::system_suffix`.
4. **`SessionMcpAttachment` + `McpHost`** already implement Streamable-HTTP MCP (with custom headers for static bearer tokens and `ToolExposure::kDeferred` + `tool_search`) and already support in-memory `explicit_servers` inside `SessionMcpAttachment`.
5. **`DaemonServer`** (`Resident Daemon`) already multiplexes warm `SessionChannel`s on one `EventLoop` + shared `HttpClient` over a `0600` Unix domain socket, reusing `RpcSessionHost` verbatim for `daemon_attach_rpc`.

However, **six concrete architectural gaps / invariant boundaries** must be resolved across `#129`–`#133`:
- **No pre-execution tool interception or blocking approval/question handshake**: `ToolPipeline` has only passive observers (`ExecutionObserver`), and nested `codemode` calls bypass `ExecuteSingleCall` altogether—meaning any approval/runtime-mode/Plan Mode gate must intercept **both** direct tool calls and nested `Script Execution` calls (including `edit_many` and nested `bash`).
- **RPC wire surface lags `Headless Core`**: `RpcMode` exposes a Pi-compatible camelCase subset (34 commands, unilateral push events, no bidirectional server→client requests), omits `SwitchBranch` / `SetProjectTrust` / `ReloadResources` / `ManageMcp` / provider-status / `at_entry` fork, swallows 11 `ReadModelPatch` variants in `JsonEventEmitter`, and buffers `toolcall_*` events until turn end instead of streaming `ToolCallDelta`.
- **Daemon bypass & async MCP startup**: `FindDaemonBypassReason` rejects `--append-system-prompt`, `--system-prompt`, `--skill`, etc., under `--daemon=on`; `DaemonServer::OpenOrReuseSession` forces `async_mcp_startup = true` and `prepare_exec_catalog = false`, which can race with `Session Genesis` freezing.
- **Ephemeral HTTP MCP is not plumbed through `SessionChannel::Options`, RPC, or Daemon**, and `McpProtocol` ignores MCP `annotations.readOnlyHint` (defaulting every MCP tool to `read_only = false`).
- **Prefix cache monotonicity constraints (`ADR-0002` + `ComputePrefixRoutingKey`)**: `Session Genesis` freezes `system` and `tools`; mutating declared `Tool Schema`s mid-session (e.g., removing write tools in Plan Mode, hot-switching `codemode.mode`, or late-connecting MCP servers) shifts `Cache Routing Key` (`pike-p-<hash>`) and breaks prefix caching.
- **No Plan Mode or structured user-input primitive in `Headless Core`** (and `extension_ui_response` in `RpcMode` is currently a silent no-op).

---

## 1. Frontend & Host Seams (`SessionChannel`, `SessionCoordinator`, `ReadModel`, `PromptRun`)

### 1.1 `SessionChannel` (In-Process Composition Root)
- **Files**: `include/pike/frontend/SessionChannel.hpp:43-179`, `src/frontend/SessionChannel.cpp:114-554`.
- **Ownership & destruction order** (`SessionChannel.hpp:35-37`, `SessionChannel.cpp:122-157`): Single Pimpl owning (reverse destruction order):
  `coordinator -> mcp -> pipeline -> offload_pool -> model_runtime -> http_client -> loop`.
- **Two constructors**:
  - `SessionChannel::Open(Options, OAuthPromptCallback)` (`SessionChannel.cpp:279-285`): owns its own `EventLoop` and `HttpClient`, creates a 2-thread `OffloadPool` unless mock/offline (`SessionChannel.cpp:414-417`).
  - `SessionChannel::OpenOnLoop(EventLoop&, Options, OAuthPromptCallback)` (`SessionChannel.cpp:287-290`): shares caller's `EventLoop` and optional `shared_http_client` (`SessionChannel.hpp:107`, `SessionChannel.cpp:324-336`), forcing `OffloadPool::CreateInline(loop)` so the reactor remains single-threaded (`SessionChannel.cpp:414-417`).
- **Public surface** (`SessionChannel.hpp:131-161`): `Loop()`, `Models()`, `Snapshot()`, `EnsureFullHistoryLoaded()`, `LastRunError()`, `Submit(SessionCommand)`, `Subscribe(EventCallback)`, `SwitchModel()`, `CycleModel()`, `CycleThinkingLevel()`, `WorkspaceRoot()`, `SessionDir()`, `ActiveToolNames()`, `StartupDiagnostics()`.
- **Gap**: `SessionChannel::Options` (`SessionChannel.hpp:65-108`) has no field for in-memory `explicit_servers` (MCP), no host-supplied `system_suffix` entries, and no tool-interception/runtime-mode config.

### 1.2 `SessionCommand` & Admission Policy
- **Files**: `include/pike/session/SessionCommand.hpp:19-211`, `src/session/SessionCoordinator.cpp:443-475, 2148-2275`.
- **28 command variants** with compile-time uniqueness check (`SessionCommand.hpp:196-211`), partitioned into 3 admission classes (`SessionCoordinator.cpp:443-475`):
  - **`kAlways`** (allowed even if closing/active): `InterruptRun`, `AbortRetry`, `AbortUserBash`, `ClearQueuedPrompts`.
  - **`kOpenSession`** (allowed while a `Prompt Run` is running): `SubmitPrompt` (enqueues into `Prompt Queue` unless `reject_if_busy`), `StopBackgroundJob`, `SetThinkingLevel`, `SetQueueMode`, `SetAutoCompaction`, `SetAutoRetry`, `UpdateUserSettings`, `SetSessionName`, and `ManageMcp{McpAction::kSync}`.
  - **`kIdleOnly`** (rejected while `HasActiveWork()` is true): `SwitchBranch`, `RunUserBash`, `SwitchModel`, `CompactSession`, `AppendBranchSummary`, `NewSession`, `ResumeSession`, `SetEntryLabel`, `ForkSession`, `CloneSession`, `ImportSession`, `ExportSession`, `SetProjectTrust`, `ReloadResources`, `ManageMcp` (non-sync), `CloseSession`.
- **Non-blocking admission**: `Submit()` never calls `EventLoop::RunUntil()` (`SessionCoordinator.hpp:264-272`); async operations run via `ActiveTaskSlot`s (`active_user_bash`, `active_compact`, `active_branch_summary`, `active_reload`, `active_mcp`, `SessionInternal.hpp:641-645`) or `active_run` (`PromptRun`).
- **Active work vs Background Jobs** (`SessionCoordinator.cpp:1826-1831, 2340-2352`): Detached **Background Jobs** do **not** make `HasActiveWork()` true and do **not** block `turn_settled()`, keeping interactive input unlocked; they only make `quiescent()` false.

### 1.3 `ReadModel` & `ReadModelBroker`
- **Files**: `include/pike/session/ReadModel.hpp:29-600`, `src/session/ReadModel.cpp:184-730`.
- **Projection invariant**: `ReadModelBroker::Subscribe` synchronously delivers the current `ReadModelBase` snapshot and then every monotonically numbered `ReadModelPatch` (`revision = previous + 1`, `ReadModel.cpp:664-715`). `ApplyReadModelPatches` fails on any revision gap (`ReadModel.hpp:515-519`). Re-entrant publishes queue into `outbox_` and drain in order (`ReadModel.cpp:647-672`).
- **29 `ReadModelPatchPayload` variants** (`ReadModel.hpp:476-492`): cover prompt admission, queue updates, assistant text/reasoning deltas, record appends, tool start/output/progress/phase/completion, background job start/finish, user bash delta/finish, branch switch, interrupt, retry schedule/countdown/start, compaction start/finish, settings changes, `RunFinished`, `SessionReplaced`, `SessionHistoryHydrated`, `SessionExported`, `ResourcesReloaded`, `McpStateUpdated`, `SessionClosed`.
- **Split quiescence** (`ReadModel.hpp:192-209`):
  - `turn_settled()` / `settled()`: `status != kRunning && queued_prompts.empty()`.
  - `has_active_background_jobs()`: `!active_background_jobs.empty()`.
  - `quiescent()`: `turn_settled() && !has_active_background_jobs()`.
- **Run outcomes** (`include/pike/session/RunOutcome.hpp:12-16`, `src/session/ReadModel.cpp:151-180, 327-342`): `RunOutcome::{kCompleted, kAborted, kError}`. `Aborted` is a peer of `Error`, never populates `last_error_code`/`last_error_message`.

### 1.4 `PromptRun` Lifecycle & Gaps
- **File**: `src/session/PromptRun.cpp:541-1361`.
- **Turn loop** (`PromptRun.cpp:1150-1251`):
  1. `StagePrefixRecords()` (`PromptRun.cpp:667-746`): stages `SessionGenesisRecord` (once per branch) or `RuntimeContextDeltaRecord` (`kind = "resources_reload"`) if sections or tools drifted since genesis/last delta.
  2. `MaybeProactiveCompact()` (`PromptRun.cpp:855-878`): checks anchored context tokens against `context_window_tokens - reserve_tokens`; if compacted, re-stages prefix records.
  3. `StreamTurnWithRecovery()` (`PromptRun.cpp:983-1066`): builds `InferenceRequest`, streams via `ModelRuntime::Inference().Stream()`.
     - **Live streaming**: Only `TextDelta` (`AssistantTextDelta`) and `ReasoningDelta` (`AssistantReasoningDelta`) are published live (`PromptRun.cpp:1005-1010`). **`ToolCallDelta` is accumulated internally in `StreamedTurn` (`PromptRun.cpp:416-444`) and is NOT projected as a live `ReadModelPatch`!**
     - **Structured `RecoveryPolicy`** (`PromptRun.cpp:791-814`): inspects only `ErrorCode` and `partial_output_emitted` (never retries once partial output was emitted): `kContextLengthExceeded` → reactive overflow compaction (`max_compactions = 2`); `kRateLimited | kNetworkError | kTimeout | kUpstreamServerError` → reactor backoff timer (`RecoveryRetryScheduled` / `RecoveryRetryCountdown` / `RecoveryRetryStarted`, `max_retries = 4`).
  4. `Commit(AssistantTurnRecord)` (`PromptRun.cpp:1214-1222`): flushes staged genesis/delta/user records + assistant record atomically via `CommitRecords`.
  5. If `tool_calls.empty()`: drains `Prompt Queue` (`kSteer` then `kFollowUp`, `PromptRun.cpp:1224-1234`), or finishes with `RunFinished`.
  6. If `tool_calls` present: `ExecuteAndCommitToolBatch()` (`PromptRun.cpp:1068-1148`) awaits `ToolPipeline::ExecuteBatch()`, commits `ToolExecutionRecord`s + any `CodemodeStoreRecord`s, commits `RuntimeContextDeltaRecord` (`kind = "tool_search"`) if `tool_search` promoted tools or active tools changed (`PromptRun.cpp:1130-1146`), then sets `steering_boundary = true` for the next turn.
- **Note on turn identity**: Neither `PromptRun`, `ReadModelBase`, nor `ReadModelPatch` assigns an explicit `run_id` or `turn_id` today (only `prompt_runs` counter on `ReadModelBase:168` and per-record `record_id` once committed).

---

## 2. RPC & Resident Daemon Seams (`RpcMode`, `DaemonCommand`, `ADR-0001`)

### 2.1 `RpcMode` & `JsonEventEmitter`
- **Files**: `include/pike/cli/RpcMode.hpp:19-56`, `src/cli/RpcMode.cpp:72-1518`, `src/cli/JsonEventStream.hpp:20-84`, `src/cli/JsonEventStream.cpp:168-683`, `docs/rpc.md:1-16`.
- **Clean host decoupling**: `RpcSessionHost(SessionChannel&, OutputLineFn)` (`RpcMode.hpp:19-51`) owns no file descriptors; `RunRpcMode()` (`RpcMode.cpp:1360-1517`) wires non-blocking `STDIN_FILENO`/`STDOUT_FILENO` via `PipeFramer` + `ReactorLineWriter`, while `DaemonServer::HandleDaemonAttachRpc` (`DaemonCommand.cpp:2406-2417`) attaches the exact same `RpcSessionHost` to a Unix client socket.
- **Current wire protocol shape**:
  - Frozen Pi-compatible camelCase NDJSON (`kAllowNonSnakeCase = true`, `RpcMode.cpp:61, 75, 87`).
  - **34 inbound commands** (`RpcMode.cpp:1146-1331`): `prompt`, `steer`, `follow_up`, `abort`, `clear_queue`, `new_session`, `get_state`, `set_model`, `cycle_model`, `get_available_models`, `set_thinking_level`, `cycle_thinking_level`, `get_available_thinking_levels`, `set_steering_mode`, `set_follow_up_mode`, `compact`, `set_auto_compaction`, `set_auto_retry`, `abort_retry`, `bash`, `abort_bash`, `stop_background_job`, `get_session_stats`, `export_html` (returns error), `switch_session`, `fork`, `clone`, `get_fork_messages`, `get_entries`, `get_tree`, `get_last_assistant_text`, `set_session_name`, `get_messages` (with `include_compacted`, per `docs/rpc.md`), `get_commands`.
  - `extension_ui_response` is explicitly ignored (`RpcMode.cpp:876`).
  - **Outbound events** (`JsonEventStream.cpp:168-562`): `agent_start`, `turn_start`, `message_start`, `message_update` (`thinking_start/delta/end`, `text_start/delta/end`, `toolcall_start/delta/end`), `message_end`, `turn_end`, `agent_end`, `agent_settled`, `entry_appended`, `tool_execution_start`, `tool_execution_update`, `tool_execution_end`, `background_job_started`, `background_job_finished`, `queue_update`, `compaction_start`, `compaction_end`, `auto_retry_start`, `auto_retry_end`, `bash_execution_update`, `session_info_changed`, `thinking_level_changed`.
- **Concrete RPC gaps vs `Headless Core` and T3 needs**:
  1. **No bidirectional server→client request primitive**: `RpcSessionHost` only sends `response` (to client requests) and fire-and-forget events; there is no server-initiated request ID / correlation / timeout / abort mechanism for tool approvals or structured user questions.
  2. **Missing commands already implemented in `SessionCoordinator`**: `switch_branch` (critical for in-place rollback without creating a new session file), `fork` with `at_entry = true` (hardcoded `false` at `RpcMode.cpp:1264`), `set_project_trust`, `reload_resources`, `manage_mcp`, `set_entry_label`, `export_session`, `import_session`, `update_user_settings`, plus catalog/health queries (`get_provider_statuses`, `refresh_models`, `get_mcp_servers`, `list_sessions`).
  3. **11 `ReadModelPatch`es silently dropped** (`JsonEventStream.cpp:545-556`): `BranchSwitched`, `InterruptRequested`, `RecoveryRetryCountdown`, `RecoveryRetryStarted`, `SessionHistoryHydrated`, `SessionExported`, `ResourcesReloaded`, `McpStateUpdated`, `SessionClosed`, `ToolPhaseChanged`, `UserBashFinished` (the last replies only to pending `bash` RPC).
  4. **No live tool-call argument streaming**: `toolcall_start`/`toolcall_delta`/`toolcall_end` are emitted in a burst only when `RecordAppended(AssistantTurnRecord)` arrives (`JsonEventStream.cpp:280-299`).
  5. **No `ReadModelBase` snapshot / revision cursor over RPC**: `get_state` (`RpcMode.cpp:961-994`) returns a partial camelCase subset (omitting `active_tools`, `streaming_text`, `recovery`, `mcp_servers`, `resources`, `revision`, `active_cursor`, `last_outcome`).
  6. **Shutdown behavior**: stdin EOF calls `RequestShutdown()` (`InterruptRun` + `AbortUserBash`) and waits until `IsIdle()` and stdout drains (`RpcMode.cpp:1424-1429, 1382-1387`).

### 2.2 `Resident Daemon` & `ADR-0001` Invariants
- **Files**: `include/pike/cli/DaemonCommand.hpp:20-121`, `src/cli/DaemonCommand.cpp:54-3969`, `src/cli/CliApp.cpp:493-521`, `docs/adr/0001-opt-in-daemon-routing.md`.
- **Architecture**: Single-threaded `EventLoop` listening on `0600` `AF_UNIX` stream socket (`PIKE_DAEMON_SOCKET` → `$XDG_RUNTIME_DIR/pike/daemon.sock` → `<state_dir>/daemon.sock`, `DaemonCommand.cpp:761-773, 902-919`), sharing one `pike::HttpClient` (`shared_http`, `DaemonCommand.cpp:1634-1639`) across all hosted `ResidentSession`s via `SessionChannel::OpenOnLoop`.
- **Control protocol** (`DaemonCommand.cpp:2420-2561`): NDJSON over Unix socket with 7 commands: `daemon_ping`, `daemon_list_sessions`, `daemon_open_session`, `daemon_close_session`, `daemon_run` (one-shot or streaming JSONL), `daemon_attach_rpc` (upgrades connection to unbounded `PipeFramer` + `RpcSessionHost` passthrough, `DaemonCommand.cpp:2339-2418`), `daemon_shutdown`.
- **Enforced `ADR-0001` invariants**:
  1. **Opt-in routing, no implicit auto-spawn**: Default `DaemonRoutingMode::kOff`; `auto` falls back in-process when no daemon listens; explicit `--daemon-key` escalates to `kRequire` (`CliApp.cpp:493-521`, `DaemonCommand.cpp:3648-3677`). Non-routed modes (TUI, `--mode agents`) ignore `PIKE_DAEMON` and reject `--daemon=on` / `--daemon-key` (`CliApp.cpp:496-504`).
  2. **Profile (`--agent-dir`) isolation**: Clients verify `daemon_ping.data.agent_dir == client_agent_dir` before routing (`DaemonCommand.cpp:2720-2753`).
  3. **1:1 exclusive attachment**: A `ResidentSession` rejects any second concurrent client with `ErrorCode::kBusy` (`DaemonCommand.cpp:1849-1855, 2220-2229, 2380`).
  4. **Quiescent-only eviction**: `IsEvictable` (`DaemonCommand.cpp:1105-1111`) requires `!ephemeral && !attached_client_id && !active_run && channel->Snapshot().quiescent()`. Idle TTL defaults to 30m (`--idle-ttl`, `0` disables); `max_sessions` defaults to 16 with LRU eviction of evictable sessions (`DaemonCommand.cpp:1493-1529`).
  5. **Strict creation-profile compatibility on keyed reuse**: `CheckReuseCompatibility` + `CheckRuntimeFlagDrift` (`DaemonCommand.cpp:1669-1835`) fail fast if `cwd`, `session_dir`, `session_mode`/`session_arg`/`session_id`, `background_tasks`, `tools`, `exclude_tools`, `codemode_mode`, `no_builtin_tools`, `no_tools`, `no_mcp`, `project_trust`, or resource flags drift. Model, thinking level, and session name *are* dynamically updated on reuse (`DaemonCommand.cpp:1860-1925`).
  6. **Disconnect abort semantics**: `CloseClient` (`DaemonCommand.cpp:1202-1266`) calls `rpc_host->RequestShutdown()` and submits `InterruptRun{}` if `kRunning`, clears `attached_client_id`, immediately erases ephemeral sessions, and retains keyed sessions (which stay warm for later re-attach, while running **Background Jobs** continue and prevent eviction until complete).
- **Critical daemon caveats for T3 Code (`#130`, `#132`)**:
  - **Bypass list** (`FindDaemonBypassReason`, `DaemonCommand.cpp:430-452`): `--api-key`, `PIKE_MOCK_SSE`, `PIKE_MOCK_SSE_DIR`, `PIKE_TRACE`, `--system-prompt`, `--append-system-prompt`, `--skill`, `--prompt-template`, `--theme` bypass the daemon (and fail fast under `--daemon=on`). To pass host-supplied instructions or ephemeral HTTP MCP servers over a `Resident Daemon`, `DaemonRequestWire` + `SessionCreationProfile` must be extended explicitly rather than using CLI flags.
  - **Hardcoded daemon open flags** (`DaemonCommand.cpp:1555-1556`): `OpenOrReuseSession` forces `prepare_exec_catalog = false` and `async_mcp_startup = true`. See §4.3 for the `Session Genesis` race this creates with ephemeral MCP servers.
  - **Direct socket vs CLI bridge**: A Node/TypeScript host (like T3 Code) can either spawn `pike --mode rpc [--daemon=on --daemon-key <k>]` (stdio bridge `RpcDaemonBridgeClient`, `DaemonCommand.cpp:3155-3645`) OR connect directly to the `AF_UNIX` socket and speak `daemon_attach_rpc` / `daemon_list_sessions` / `daemon_close_session` without spawning a bridge subprocess per thread.

---

## 3. Tool Execution, Interception, `Project Trust` & `codemode`

### 3.1 `ToolPipeline` Execution Model
- **Files**: `include/pike/tools/ToolPipeline.hpp:35-360`, `src/tools/ToolPipelineImpl.hpp:66-140`, `src/tools/ToolPipeline.cpp:181-1205`, `src/tools/ToolWireSchemas.hpp:26-230`, `src/tools/ToolWireSchemas.cpp:503-660`.
- **Registered tool surface**:
  - **10 built-in tools** (`ToolWireSchemas.cpp:503-660`):
    | Tool | `read_only` | `exposure` | `default_active` | Notes |
    |---|---|---|---|---|
    | `read` | `true` | `kDirect` | `true` | Text/dir/image `Read Projection`, `Read Path Recovery` |
    | `grep` | `true` | `kDirect` | `true` | Respects `.gitignore`; `structured: true` in `codemode` only |
    | `find` | `true` | `kDirect` | `true` | Respects `.gitignore`; `structured: true` in `codemode` only |
    | `ls` | `true` | `kDirect` | `false` | Opt-in via `--tools` |
    | `edit` | `false` | `kDirect` | `true` | `Fuzzy Match` + `DeviceInode` check |
    | `write` | `false` | `kDirect` | `true` | Creates parent dirs + `DeviceInode` check |
    | `bash` | `false` | `kDirect` | `true` | Process-group isolated; `background` param when enabled |
    | `bash_stop` | `false` | `kModelOnly` | `true` (if bg enabled) | Never callable inside `codemode` |
    | `tool_search` | `false` | `kModelOnly` | `false` (auto-activated for deferred MCP) | BM25 ranker promotes deferred tools |
    | `codemode` | `false` | `kModelOnly` | `false` (opt-in) | QuickJS worker; `ADR-0002` |
  - **2 nested-only `codemode` built-ins** (`ToolPipelineCodemode.cpp:84-118`): `read_many` (`read_only = true`, parent `read`) and `edit_many` (`read_only = false`, parent `edit`, atomic rollback).
  - **Dynamic tools** (`ToolPipeline.hpp:221-232`): MCP server tools (`mcp__<server>__<tool>`) and MCP resource tools (`list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource`).
- **Batch execution order** (`ToolPipeline.cpp:757-889`):
  1. `ValidateCall` validates all calls upfront (built-in `Wire Struct` validation or dynamic JSON object check).
  2. `BuildBatchSchedule` groups contiguous `read_only` calls into concurrent `WhenAll` waves; every non-`read_only` call runs serially.
  3. `ResolveCallTargets` (`ToolPipeline.cpp:545-580`) resolves paths via `ResolvePathToCwd` (`src/support/PathUtils.cpp:150-174`) and captures `DeviceInode` for `write`/`edit`. **Important**: `ResolvePathToCwd` normalizes relative paths and expands `~`, but **does NOT jail paths inside `workspace_root`** (absolute paths and `..` are permitted).
  4. `ExecuteSingleCall` (`ToolPipeline.cpp:255-276`) invokes `observer(req, kStarted)`, awaits `RunToolBody`, and invokes `observer(req, kFinished)`.
- **Current observers (`ToolPipeline.hpp:254-263`)**: `ExecutionObserver`, `OutputObserver`, `ProgressObserver`, `ToolsActivatedObserver`, `BackgroundJobStartedObserver`, `BackgroundJobCompletedObserver` — all fire-and-forget `void` callbacks. **No pre-execution hook exists.**

### 3.2 `Project Trust` Boundary
- **Files**: `include/pike/config/ProjectTrust.hpp:15-118`, `GLOSSARY.md:23-25`.
- `ProjectTrust` strictly gates startup loading of workspace-local files (`<cwd>/.pike/{config.json, mcp.json, skills, prompts, themes, SYSTEM.md, APPEND_SYSTEM.md}` and non-`$HOME` ancestor `.agents/skills`). Precedence: CLI `--approve`/`--no-approve` → absence of trust-requiring resources → `<config_dir>/trust.json` nearest ancestor → `default_project_trust` (`always | never | ask`).
- `GLOSSARY.md:25` explicitly forbids conflating **Project Trust** with workspace sandboxing or tool approval prompts.

### 3.3 `codemode` (`Script Execution`) & `ADR-0002` Invariants
- **Files**: `docs/adr/0002-codemode-parity-boundaries.md`, `src/tools/ToolPipelineCodemode.cpp:1323-1827`.
- **Nested call bypass hazard**: Inside a `codemode` script, nested tool calls enter `ExecuteNestedCallCoroutine` (`ToolPipelineCodemode.cpp:1369-1503`), which:
  - **Does NOT call `ExecuteSingleCall`** (no `ExecutionObserver` `kStarted`/`kFinished` events fire for nested calls!).
  - Dispatches `read_many` / `edit_many` directly to `ExecuteBatchFileToolCoroutine` (`ToolPipelineCodemode.cpp:1323-1366, 1387-1392`).
  - Dispatches `bash` directly to `bash_executor.StartBashForScript` (`ToolPipelineCodemode.cpp:1429-1460`).
  - Dispatches other tools directly to `ToolPipeline::Impl::RunToolBody` (`ToolPipelineCodemode.cpp:1472-1475`).
  - Note also that `codemode` can invoke **deferred** MCP tools directly via `tools.<jsName>()` without promoting them via `tool_search` (`ToolPipelineCodemode.cpp:1762-1774`).
- **`ADR-0002` hard constraints**:
  1. `codemode.mode` (`on` vs `only`) is **locked at `Session Genesis`** — never hot-switched mid-session (prevents invalidating all declared `Tool Schema`s).
  2. **Script Store** (`CodemodeStoreRecord`) commits only when a `Script Execution` finishes `completed` (256 KiB/key, 1 MiB/branch) and always replays from the branch root (surviving `Compaction Boundary`).
  3. OpenAI Responses/Codex uses Lark freeform `custom` tool grammar (`openai_lark_grammar`) with no implicit retry fallback; Anthropic, OpenAI Chat, and Gemini keep JSON `Tool Schema`.

### 3.4 Clean Design Seams for Approvals, Runtime Modes, Plan Mode & Structured Questions (`#131`, `#133`)
1. **Pre-execution authorization seam (`ToolPipeline`)**:
   - Introduce an optional coroutine-native authorization gate on `ToolPipeline` (e.g., `Task<ToolAuthorizationDecision>(ToolAuthorizationRequest, CancelToken)`) invoked **after** `ValidateCall` + `ResolveCallTargets` and **before** execution in **both** `ExecuteSingleCall` (direct calls) and `ExecuteNestedCallCoroutine` (nested `codemode` calls, including `edit_many` and nested `bash`).
   - Because `RunBatchCore`, `ExecuteNestedCallCoroutine`, and `PromptRun` are already C++23 coroutines wired with `pike::CancelToken`, suspending a tool call awaiting an external approval response is natively non-blocking on the single-threaded `EventLoop` and cancels cleanly on `InterruptRun` or client disconnect.
   - Note on `read_only` waves: if a `read_only` tool (or an MCP tool whose `readOnlyHint` is absent/false) requires approval, the gate must serialize or track multiple concurrent pending approval requests with unique `request_id`s in `ReadModelBase`. Parsing MCP `annotations.readOnlyHint` (`McpProtocol.cpp:176-229`) is strongly recommended so read-only MCP tools aren't falsely flagged as mutating.
2. **Runtime Mode switching (`approval-required`, `auto-accept-edits`, `full-access`, Plan Mode)**:
   - **Never mutate `SessionGenesisRecord::frozen_tools`** when switching modes mid-session (doing so would violate prefix cache monotonicity and `ADR-0002`).
   - Instead, store active mode in `SessionCoordinator`, project it in `ReadModelBase` + a new `ReadModelPatch`, enforce it dynamically in the pre-execution gate (allow / prompt-approval / deny with structured reason), and—when model behavior should change (e.g., entering/exiting Plan Mode)—append a `RuntimeContextDeltaRecord` (`<system_reminder>`) to `ConversationHistory`.
3. **Plan Mode & Structured User Questions (`#133`)**:
   - **Pending interaction projection in `ReadModelBase`**: Project any active pending approval, structured user question, or plan-approval request in `ReadModelBase` (with stable `request_id`, tool/question payload, and options) and resolve it via explicit `SessionCommand`s (e.g., `ResolveInteraction` / `RespondToApproval` / `RespondToUserInput`). Because `ReadModelBroker::Subscribe` delivers the full `ReadModelBase` snapshot on attach, reconnects and tests observe pending prompts deterministically without relying on transient push events.
   - **Structured questions / Plan exit tools**: Register host-neutral built-in (or opt-in `kModelOnly`) tools (e.g., `ask_user` / `exit_plan_mode`) whose `RunToolBody` suspends on a coordinator-managed pending-interaction slot via `CancelToken`, returning the user's structured answer (or plan approval/feedback) as a normal `ToolExecutionRecord`—preserving strict `Conversation History` replay and branch/fork semantics.

---

## 4. MCP, Context Compilation & Cache Monotonicity

### 4.1 `SessionMcpAttachment`, `McpHost`, `McpConfig` & Streamable-HTTP
- **Files**: `include/pike/session/SessionMcpAttachment.hpp:24-90`, `src/session/SessionCoordinator.cpp:2408-2900`, `include/pike/tools/McpConfig.hpp:20-152`, `include/pike/tools/McpHost.hpp:27-169`, `src/tools/McpHost.cpp:329-1086`, `src/tools/McpTransports.cpp:507-725`, `src/tools/McpProtocol.cpp:150-229`.
- **Streamable-HTTP transport (`McpHttpClient`, `McpTransports.cpp:507-684`)**:
  - Speaks MCP `2025-06-18` (`MCP-Protocol-Version`, `Mcp-Session-Id`, `POST` with `Accept: application/json, text/event-stream`, SSE response parsing, `DELETE` on `Stop()`).
  - Supports static custom `headers` (`McpHttpServerConfig::headers`, `McpConfig.hpp:67`, applied in `BuildHeaders`, `McpTransports.cpp:583-615`)—so `Authorization: Bearer <token>` works immediately without OAuth. (If the server returns `401`/`403` and `oauth` is unset, `PostWithAuthRetry` fails with `McpErrorKind::kAuthRequired`, lines 663–671.)
- **Existing in-memory explicit server seam**:
  - `SessionMcpAttachment`'s constructor **already accepts** `std::vector<McpServerDefinition> explicit_servers` (`SessionMcpAttachment.hpp:54-56`) alongside `SessionMcpMode::{kDisabled, kDiscoverConfig, kExplicitOnly}` (`SessionMcpAttachment.hpp:24-32`).
  - `BuildMcpConfig()` (`SessionCoordinator.cpp:2512-2531`) merges `explicit_servers` over discovered `mcp.json` (replacing matching names or appending new ones) and preserves them across `HandleReload`.
- **Tool naming & exposure**:
  - Tools register as `mcp__<server>__<tool>` (sanitized, truncated+hashed at 64 chars, `McpHost.cpp:329-344`).
  - Default server exposure is `ToolExposure::kDeferred` (`McpConfig.hpp:90`); per-tool glob overrides via `tool_exposure` (`McpHost.cpp:313-327`).
  - Any connected deferred MCP tool auto-activates built-in `tool_search` (`McpHost.cpp:679-712`, `ToolPipeline.cpp:1058-1064`).
  - **Gap**: `McpToolDescriptor` (`src/tools/McpInternal.hpp:159-164`) and `ParseToolsListResult` (`McpProtocol.cpp:176-229`) do not parse MCP `annotations.readOnlyHint`, so every MCP tool registers with `DynamicTool::read_only = false` (`McpHost.cpp:376-401`).
  - **Gap**: `McpHost` has no live `AddServer`/`RemoveServer` API; changing `explicit_servers` mid-session currently requires full `HandleReload`, which stops and restarts all MCP servers (`SessionCoordinator.cpp:2682-2735`).
  - **Security gap**: `SessionChannel::Options`, `RpcMode`, and `DaemonRequestWire` have no mechanism to inject ephemeral HTTP MCP servers in-memory; passing bearer tokens via CLI argv would expose secrets via `/proc/<pid>/cmdline`, so ephemeral server specs must arrive over stdin/socket RPC (or an in-memory `SessionChannel::Options` field / fd) and never be written to disk or persisted into `Conversation History`.

### 4.2 `ContextCompiler`, `Session Genesis`, `RuntimeContextDelta`, `CachePlan` & `CacheRoutingKey`
- **Files**: `include/pike/ai/InferenceRequest.hpp:16-143`, `include/pike/session/ConversationRecord.hpp:35-60`, `src/session/ContextPipeline.cpp:276-412`, `src/session/PromptRun.cpp:667-746`, `src/session/SessionCoordinator.cpp:122-152, 1568-1602`, `src/config/Resources.cpp:800-926`, `src/ai/ProtocolAdapters.cpp:1409-1430, 1861-1925, 2261-2290, 2422-2460`.
- **Compilation mechanics** (`ContextPipeline.cpp:310-412`):
  1. `req.system` and initial `req.tools` come from the branch's first `SessionGenesisRecord` (frozen once before turn 1 by `PromptRun::StagePrefixRecords`, `PromptRun.cpp:698-706`).
  2. Subsequent `RuntimeContextDeltaRecord`s along the lineage:
     - Non-empty `content` compiles as a `kUser` message wrapped in `<system_reminder>\n...\n</system_reminder>` (`ContextPipeline.cpp:187-191`) — strictly append-only in `req.messages`.
     - **Important**: `delta->removed_tools` and `delta->added_tools` **mutate `req.tools`** (`ContextPipeline.cpp:341-360`)!
  3. `req.system_suffix` (`InferenceRequest.hpp:125-131`): populated from `EffectiveWorkspaceSystemSuffix()` (`SessionCoordinator.cpp:1570-1602`, currently only `<cwd>` + `git_repo` + top 24 entries). Placed **outside** the cached prefix across all 4 adapters:
     - Anthropic: trailing uncached system block (`ProtocolAdapters.cpp:1416-1417`).
     - OpenAI Responses: leading developer input item (`ProtocolAdapters.cpp:1919-1922`).
     - Gemini / OpenAI Chat Completions: prepended to leading user turn (`ProtocolAdapters.cpp:2261-2289, 2433-2455`).
  4. **`CachePlan` & `CacheRoutingKey`** (`ContextPipeline.cpp:276-308, 397-410`):
     - `cache_system = true`, `cache_tools = !req.tools.empty()`, last message gets a `message_breakpoints` entry.
     - When `cache_scope == PromptCacheScope::kPrefix` (the default on `ProviderRouteConfig:106`), `routing_key = "pike-p-" + Sha256Hex(req.system, req.tools)[0..32]` — hashing `req.system` and every tool's `name`, `description`, `parameters_json`, and `openai_lark_grammar`, while **excluding** `req.system_suffix`.
     - When `cache_scope == kSession`, `routing_key = session_id.substr(0, 64)`.

### 4.3 Interaction of Ephemeral HTTP MCP & Host Instructions with Prefix Caching (`#132`)
1. **Good news — `<mcp_servers>` is secret- and URL-free**: `McpHost::RenderMcpServersSection()` (`McpHost.cpp:898-922`) renders only `- <name> (namespace mcp__<name>, <N> tools, <exposure>): <summary>`. Because neither the loopback port/URL nor the bearer token appears in the prompt, ephemeral per-session HTTP MCP servers with deterministic name/tool-count/exposure/summary produce **byte-identical `SessionGenesisRecord` and `CacheRoutingKey` across sessions**!
2. **Race condition under `async_mcp_startup = true`**: In `DaemonServer::OpenOrReuseSession` (`DaemonCommand.cpp:1556`), MCP starts asynchronously. If turn 1 executes before ephemeral HTTP MCP connects, `SessionGenesis` freezes *without* `<mcp_servers>` and *without* `tool_search`; when MCP connects later, `ManageMcp{kSync}` rebuilds sections and the next turn emits a `RuntimeContextDeltaRecord` that **appends `tool_search` (or direct tools) to `req.tools`, changing `CacheRoutingKey` and breaking the tool-prefix cache**. **Invariant for `#132`**: Ephemeral host MCP servers must finish connecting before the first `PromptRun` freezes `SessionGenesis` (either via a barrier before `StagePrefixRecords` or synchronous handshake at attach/open).
3. **Deferred `tool_search` vs `codemode`**:
   - Keeping ephemeral MCP tools `kDeferred` avoids bloating `SessionGenesisRecord::frozen_tools`.
   - When the model calls `tool_search`, promoted schemas append to `RuntimeContextDeltaRecord::added_tools` → mutating `req.tools` and shifting `ComputePrefixRoutingKey` on the next turn (system prefix stays intact on Anthropic, but tool cache & OpenAI prefix routing key change once upon promotion).
   - When `codemode` is enabled, scripts can call deferred MCP tools directly (`ToolPipelineCodemode.cpp:1762`) **without** mutating `req.tools` or `CacheRoutingKey` at all.
4. **Host-supplied instructions placement**:
   - **Static host instructions** (identical across sessions for a host, e.g., T3 Code general capabilities) belong in `append_system_prompt` → `<addendum>` section (`Resources.cpp:858-860`) → frozen in `SessionGenesis` and shared across sessions via `kPrefix`.
   - **Per-session / per-turn volatile host context** (e.g., thread-specific hints, dynamic environment notes) must NOT enter `SessionGenesis`; it belongs in an extensible `system_suffix` (outside `ComputePrefixRoutingKey`) or in append-only `RuntimeContextDeltaRecord`s for mid-session transitions.

---

## 5. Persistence, Branching, Models, Usage & Supporting Capabilities

### 5.1 `ConversationHistory` & `SessionStore`
- **Files**: `src/session/SessionInternal.hpp:40-375`, `src/session/SessionStore.cpp:121-1900`, `include/pike/session/SessionDirectory.hpp:19-189`, `include/pike/session/ConversationRecord.hpp:198-205`.
- **Storage**: Append-only JSONL (`kCurrentSessionVersion = 3`, `0600`, `O_CREAT | O_EXCL`, `ftruncate` rollback on partial append, `SessionStore.cpp:121-184`), lazily created on first record commit, organized under `<data_dir>/sessions/--<encoded-cwd>--/` (`SessionDirectory.hpp:70-77`).
- **15 `ConversationRecord` variants** (`ConversationRecord.hpp:198-205`): `SessionGenesisRecord`, `RuntimeContextDeltaRecord`, `UserPromptRecord`, `AssistantTurnRecord`, `ToolExecutionRecord`, `UserBashRecord`, `CustomMessageRecord`, `ModelChangeRecord`, `ThinkingLevelChangeRecord`, `UsageRecord`, `BranchSummaryRecord`, `CompactionBoundaryRecord`, `LabelRecord`, `SessionInfoRecord`, `CodemodeStoreRecord`.
- **Lazy pre-compaction hydration**: `LoadSession(..., lazy_pre_compaction)` defers parsing pre-compaction lines (`has_deferred_prefix`); `EnsureFullHistoryLoaded()` hydrates on demand and emits `SessionHistoryHydrated` (`SessionCoordinator.cpp:1172-1186`).
- **Branching & Rollback primitives**:
  - `SwitchBranch` (`SessionCoordinator.cpp:1862-1952`): moves `active_cursor` in-place to any ancestor/node `record_id` (or empty to reset to root), optionally generates a `BranchSummaryRecord`, syncs promoted tools (`SyncActiveToolsFromHistory`), and keeps `Script Store` isolated to the active lineage (`CollectCodemodeStore`, `SessionStore.cpp:1563-1583`). **Natural fit for T3 thread rollback—currently missing from `RpcMode`!**
  - `ForkSession` (`SessionCoordinator.cpp:1243-1303`): creates a new `.jsonl` file from `BranchLineage(target_leaf_id)` with `parent_session` pointing to the source locator. Supports both `at_entry = true` (include entry) and `at_entry = false` (cut before user message and populate `forked_editor_text`). (`RpcMode` hardcodes `at_entry = false`.)
  - `CloneSession` (`SessionCoordinator.cpp:1305-1337`): copies all records and active cursor into a new `.jsonl` file.
  - Note: Pike persists **conversation history only**; it has no filesystem checkpoint/revert store (aligning cleanly with T3's own filesystem checkpoints paired with Pike's `SwitchBranch`).

### 5.2 `ModelRuntime`, `ModelCatalog` & `ProviderCredentialStore`
- **Files**: `include/pike/ai/ModelRuntime.hpp:147-487`, `include/pike/ai/ModelInfo.hpp:14-204`, `include/pike/ai/ProviderTypes.hpp:21-267`, `include/pike/ai/Thinking.hpp:17-156`, `include/pike/config/ProviderCredentialStore.hpp:14-63`, `src/cli/ProviderCommand.cpp:358-420, 961-1030`.
- **Four wire protocols** (`ProviderTypes.hpp:21-37`): `anthropic-messages`, `openai-responses`, `google-generative-ai`, `openai-completions`.
- **Four built-in `Provider Presets`** (`ProviderTypes.hpp:50-52`): `anthropic`, `openai`, `gemini`, `openrouter` (inactive until credentialed or configured) plus arbitrary custom routes in `config.json`.
- **Credentials (`ProviderCredentialStore.hpp:21-62`, `ProviderTypes.hpp:147-151`)**: Mode-`0600` `<data_dir>/provider-credentials.json` (fail-closed on symlink or group/world bits). Auth precedence: direct override > explicit env var > stored key > explicit auth header > unauthenticated loopback.
- **Four-tier `Model Catalog`** (`ModelInfo.hpp:105-168`): `kDeclared > kDiscovered > kCached > kHeuristic > kUnknown` with per-field `MetadataProvenance`, ETag/TTL disk cache (`model-catalog-cache.json`, default 1h TTL), `ThinkingLevel` (`off | minimal | low | medium | high | xhigh | max`) clamped per model (`ClampThinking`), and live `CatalogUpdated` subscriptions (`SessionCoordinator.cpp:698-702, 1423-1449`).
- **Health & discovery seams for T3**:
  - `pike provider list --json` (`ProviderCommand.cpp:379-413`) already emits structured JSON (`default_model`, `providers[]` with `name`, `protocol`, `base_url`, `endpoint_url`, `is_preset`, `configured`, `ready`, `auth_source`, `model_count`, `missing_reason`).
  - **Gap**: `pike --list-models` (`ProviderCommand.cpp:961-1030`) has no `--json` flag (table output only), and `RpcMode` has `get_available_models` / `get_available_thinking_levels` but no `get_provider_statuses` or `refresh_models` command.
  - **One-shot `textGeneration`**: `ModelRuntime::Inference().Stream()` is decoupled from sessions; headlessly, `pike -p --no-session --no-tools` or daemon `daemon_run` with `in_memory: true, no_tools: true` works out of the box.

### 5.3 Token Usage, Attachments, Skills/Prompt Templates & Background Jobs
- **Token usage & cost accounting** (`StreamEvent.hpp:36-99`, `ReadModel.hpp:535-567`, `ReadModel.cpp:97-145, 550-585`, `JsonEventStream.cpp:597-632`):
  - Per-turn `TokenUsage` tracks `input`, `output`, `cache_read`, `cache_write`, optional `cache_write_1h`, optional `reasoning`, `total_tokens`, and `TokenCost` (`CostSource::{kUnknown, kProvider, kEstimated}` + `list_total`).
  - `ComputeSessionStats()` aggregates totals across all records and computes post-compaction `context_tokens` / `context_window` percentage. Emitted in `message_end`, `turn_end`, `get_session_stats`, and `daemon_run`.
- **Attachments** (`ModelMessage.hpp:29-33`, `RpcMode.cpp:74-84, 277-285, 409-473`):
  - Images (`ImageBlock`: base64 `data` + `mime_type`) are first-class in `SubmitPrompt`, `RpcMode` (`images[]`), and `DaemonRequestWire` (`images[]`).
  - Text/file attachments (`@path`) are formatted as `<file name="...">` in CLI `BuildPrintInput` (`RpcMode.cpp:432-459`), not as a structured field on `SubmitPrompt` or RPC.
- **Skills & Prompt Templates** (`include/pike/config/Skills.hpp`, `PromptTemplates.hpp`, `SessionCoordinator.cpp:1055-1066`, `ReadModel.cpp:616-638`, `RpcMode.cpp:1072-1098`):
  - Discovered per workspace (project `.pike/skills`, ancestor `.agents/skills` gated by `Project Trust`, plus user dirs).
  - `SessionCoordinator::ExpandUserPrompt` expands `/skill:<name>` and `/<template>` automatically on `SubmitPrompt`; `RpcMode::get_commands` enumerates them with `name`, `description`, `source`, and `sourceInfo`.
- **Background Jobs & `AgentPool`**:
  - **Background Jobs** (`BackgroundJob.hpp`, `SessionCoordinator.cpp:812-839, 1651-1723`, `JsonEventStream.cpp:469-481`): session-scoped detached `bash` jobs with live `background_job_started` / `background_job_finished` events, `Output Spill` paths, `stop_background_job` RPC command, and automatic synthetic wake-up (`RuntimeContextDeltaRecord`, `kind = "background_job_completed"`).
  - **`AgentPool`** (`include/pike/agents/AgentPool.hpp:17-85`): runs independent in-memory `SessionChannel`s on a single `EventLoop` (for `--mode agents`, with `warm_prefix_cache` leader scheduling). It is a batch CLI runner, not an in-session child-agent / delegation tool.

---

## 6. Capability-to-Seam Matrix (Feeding `#129`–`#133`)

| T3-Needed Capability | Existing Pike Seam | Gap / Conflict with Invariant | Downstream Ticket |
|---|---|---|---|
| **Domain vocabulary (`Provider` disambiguation, Host, Interaction/Approval, Plan Mode)** | `GLOSSARY.md` defines `Provider Adapter`/`Preset` for LLM vendors, `Project Trust` for startup files | `Provider` collides with T3's coding-agent provider; no canonical terms for external host, tool authorization gate, or user interaction | `#129` |
| **Wire protocol, streaming events & `ReadModel` hydration** | `RpcSessionHost` (`SessionChannel&` + `OutputLineFn`), `JsonEventEmitter`, `ReadModelBroker` | Pi camelCase subset lacks bidirectional server→client requests, `switch_branch`, `at_entry` fork, provider/MCP inspection, live `ToolCallDelta`, `turn_id`, and drops 11 `ReadModelPatch`es | `#130` |
| **Warm `Resident Daemon` attachment** | `DaemonServer` (`AF_UNIX` NDJSON, `daemon_attach_rpc`, shared `HttpClient`, `ADR-0001` 1:1 attach & quiescent eviction) | `FindDaemonBypassReason` rejects `--append-system-prompt`/`--skill`; `OpenOrReuseSession` forces `async_mcp_startup=true` & `prepare_exec_catalog=false`; no ephemeral MCP fields on `DaemonRequestWire` | `#130`, `#132` |
| **Tool interception, approvals & `RuntimeMode` switching** | `ToolPipeline` coroutine `ExecuteBatch` + `CancelToken`; `read_only` metadata on built-ins | No pre-execution async gate; `codemode` nested calls (`ExecuteNestedCallCoroutine`) bypass `ExecuteSingleCall` & `ExecutionObserver`; MCP `readOnlyHint` ignored; cannot mutate `frozen_tools` mid-session | `#131` |
| **Ephemeral HTTP MCP injection (bearer token + deferred `tool_search`)** | `McpHttpClient` (Streamable-HTTP + custom headers), `SessionMcpAttachment` (`explicit_servers`), `ToolExposure::kDeferred`, URL-free `<mcp_servers>` | Not plumbed through `SessionChannel::Options` / RPC / Daemon; `async_mcp_startup=true` races `Session Genesis`; `tool_search` promotion mutates `req.tools` & shifts `CacheRoutingKey`; no per-server dynamic add/remove without full MCP reload | `#132` |
| **Host-supplied instructions & prefix cache stability** | `append_system_prompt` (`<addendum>` in `SessionGenesis`) and `InferenceRequest::system_suffix` (uncached, excluded from `CacheRoutingKey`) | `system_suffix` currently hardcodes `<cwd>` only; `--append-system-prompt` triggers daemon bypass | `#132`, `#130` |
| **Plan Mode & structured user questions** | `RuntimeContextDeltaRecord` (`<system_reminder>`), `ToolExposure::kModelOnly`, `ReadModelBase` snapshot projection, `CancelToken` | No Plan Mode state/command/policy, no structured-question tool or pending-interaction slot in `ReadModelBase`, `extension_ui_response` is a no-op in `RpcMode` | `#133` |
| **Branching/rollback, models, health & usage** | `SwitchBranch`, `ForkSession`, `CloneSession`, `ModelRuntime`, `pike provider list --json`, `TokenUsage`/`SessionStats` | `SwitchBranch` & `at_entry` fork missing in `RpcMode`; `pike --list-models` lacks `--json`; no `get_provider_statuses` / `refresh_models` RPC | `#130` |
