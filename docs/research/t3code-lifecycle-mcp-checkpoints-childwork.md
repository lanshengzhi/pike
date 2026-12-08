# T3 Code Provider Lifecycle, Ephemeral MCP Bridge, Checkpoints, and Child-Work Mechanics

- **Primary source repo**: `/home/lansy/Work/github/coding-agent/t3code` @ `6e864a17b24898fb91aee5dcb0ef145659c26111`
- **Ticket**: `lanshengzhi/pike#127` (under map `#125`: *Make Pike the best-fit T3 Code provider*)
- **Downstream consumers**: `#130` (wire protocol, transport, and Resident Daemon attachment model), `#132` (ephemeral HTTP MCP injection and Session Genesis cache stability), and session-lifecycle / checkpoint / child-work design.

---

## Executive Summary

T3 Code's orchestration v2 treats every provider as an isolated `ProviderInstance` created inside a scoped Effect `ProviderInstanceRegistry` and driven via `ProviderAdapterV2` / `ProviderAdapterV2SessionRuntime`. Five load-bearing architectural invariants govern how Pike should integrate:

1. **Session & process lifetimes are managed by `ProviderSessionManagerV2` with explicit single- vs multi-thread semantics.** Exclusive sessions (`supportsMultipleProviderThreadsPerSession: false`) are scoped per thread and torn down on detach/idle; shared sessions (`supportsMultipleProviderThreadsPerSession: true`, e.g., Codex app-server) host multiple app threads with per-thread idle `unloadThread` and load-key caching. Idle timeout defaults to **2 min** for resumable providers (`canResumeAfterRestart` / `supportsNativeResume`) and **30 min** for non-resumable ones, with up to **4 hours** (`maxIdlePinMs`) of pinning (unbounded if `backgroundTasksEndWithProcess: true` or a listening agent server exists). **Any `runtimeMode`, `instanceId`, or `workspace` change triggers `restart_and_resume`** in `ProviderSessionTransitionPolicy` — model switches can stay in-session via `apply_on_next_turn` + optional `applyModelSelection`.
2. **T3's ephemeral MCP server is a single Streamable HTTP endpoint (`POST`/`DELETE /mcp`) authenticated by a per-thread 32-byte `Bearer` token** stored in `McpSessionRegistry` (SHA-256 hashed, 24 h dual-clock liveness window) and published to adapters via `McpProviderSessions`. Clients opt into server-side deferral via `t3-tool-exposure: deferred` (dynamic `notifications/tools/list_changed`) or `t3-tool-exposure: deferred-proxy` (fixed core + `tool_search` + `tool_call`), OR handle deferral natively (e.g., `PiDriver`'s extension with `exposure: "deferred" | "direct"` or Claude's `ToolSearch`). Crucially for `#132`, **T3 reuses a thread's MCP bearer token across workspace handoffs and restarts as long as capabilities and instance match**, and `McpProviderSessionTools.fingerprint` lets an adapter detect config/tool drift.
3. **T3 owns filesystem checkpoints (`appCanCheckpointFilesystem: true`) via Git refs (`refs/t3/checkpoints/...`)**, completely separate from provider conversation state. On rollback (`CheckpointRollbackService`), T3 calls `session.rollbackThread(...)` *first*, then restores Git refs across the root and repository scopes (only if `isCheckpointRestoreIsolated` passes). Native conversation rollback and `canForkFromTurn: true` avoid lossy inline history handoffs — Pi demonstrates the exact pattern for a branched JSONL **Session Store** (`switch_session` + tree-branch verification + fork at entry ID). Providers that also implement `injectHistory` (currently only Codex via `thread/inject_items`) avoid prepending inline history to the user's prompt.
4. **Child work is split into two distinct tracks**: (a) T3 `app_owned` delegations (`delegate_task` MCP tool, creating full child threads woken via `ProviderContinuationService`) and (b) `provider_native` subagents / background tasks (`subagent.updated`, `background_work.updated`, `background_work.lost`, `pendingBackgroundTasks` on `provider_thread.updated`). Only providers that implement `awaitBackgroundTasks` advertise `supportsBackgroundWait: true` (unlocking the `t3_background_wait` MCP tool). Antigravity's `AntigravityChildWork.ts` exists only because `agy acp` hides subagent lifecycles on disk (SQLite protobufs + inbox JSON + `transcript.jsonl`) — a first-party Pike protocol should emit structured events directly and never require disk scraping.
5. **`textGeneration` (`ProviderTextGeneration`) runs outside interactive thread sessions** as short-lived, tool-disabled, ephemeral structured-JSON calls (`generateThreadTitle`, `generateCommitMessage`, `generatePrContent`, `generateBranchName`, `generateTranscriptionPostProcessing`, plus read-only `generateReviewGuide`). If Pike exposes a fast, no-tools, `--no-session` (or ephemeral **Resident Session**) JSON execution mode, it cleanly supports all non-investigative `textGeneration` operations (and read-only review guides if it enforces read-only tool policy).

---

## 1. Process & Session Lifecycle

### 1.1 Host, Instance Registry, and Provider Registry

| Layer | Primary Source | Role & Invariants |
|---|---|---|
| `ProviderHost` / `ProviderHostLive` | `packages/provider-core/src/server/ProviderHost.ts:16-65`, `apps/server/src/provider/ProviderHostLive.ts:20-103` | Exposes server paths (`cwd`, `baseDir`, `stateDir`, `providerStatusCacheDir`, `attachmentsDir`), live `ServerSettings` (`get`, `withSnapshot`, `changes`, `subscribe`), `shouldRunBackgroundWork`, `awaitServerReady`, `trackAgent` (port scanner hook for `T3CODE_THREAD_ID`), attachment/extracted-text resolvers, per-binding encrypted `credentials(namespace, bindingId)`, and `compatibility(driver, version)` from `ModelManifest`. |
| `ProviderDriver` / `ProviderInstance` | `packages/provider-core/src/server/driver.ts:44-143` | Each driver creates isolated `ProviderInstance` values inside a per-instance Effect `Scope`. An instance bundles `continuationIdentity` (`{ driverKind, continuationKey }`), `snapshot` (`ManagedServerProvider`), optional `snapshotForCwd`, `orchestrationAdapter` (`ProviderAdapterV2`), `textGeneration`, and optional `auth` / `usage` / `acpSessionManagement`. |
| `ProviderInstanceRegistry` | `apps/server/src/provider/ProviderInstanceRegistry.ts:36-795` | Reconciles `ProviderInstanceConfigMap` under a `Semaphore(1)` (`:648-656`). Presentation-only changes (`displayName`, `accentColor`, `usageAccess`) restamp snapshots in place without tearing down sessions (`runtimeEqual`, `:75-84`). Runtime/config/secret changes close the old instance's `childScope` *before* creating the replacement (`:461-488`). Adds a `retired: Deferred<void>` finalizer **last** (so it fires **first** during LIFO scope close) and attaches `retired: Deferred.await(retired)` onto `orchestrationAdapter` (`:416-425`) so `ProviderSessionManager` learns of teardown before subprocesses die. |
| `ProviderRegistry` | `apps/server/src/provider/ProviderRegistry.ts:62-796` | Aggregates `ServerProvider` snapshots across all `ProviderInstance`s, persists machine-level status caches (excluding `workspaceSnapshots`), merges transient failed checks to retain ready model catalogs (`mergeProviderSnapshot`, `:384-442`), manages up to 16 `workspaceSnapshots` per provider (`:182`), and classifies version compatibility against `ModelManifest`. |

### 1.2 `ProviderAdapterV2` and `ProviderAdapterV2SessionRuntime` Contract

Defined in `packages/provider-core/src/server/ProviderAdapter.ts:569-945`:

- **Adapter-level methods** (`ProviderAdapterV2`, `:911-945`):
  - `getCapabilities()` → `OrchestrationV2ProviderCapabilities`
  - `planSelectionTransition({ current, target, sessionCapabilities })` → `apply_on_next_turn | restart_session | create_with_handoff | reject` (`packages/provider-core/src/server/selectionTransition.ts:9-13`)
  - `openSession(input)` → `Effect<ProviderAdapterV2SessionRuntime, ProviderAdapterV2Error, Scope.Scope>` (process/connection lifetime is bound to the passed `Scope`)
  - Optional: `checksVersionAtHandshake`, `retired`, `needsOwnTurn` (synchronous, no I/O check for whether `steerTurn` would decline text).
- **Session-runtime methods** (`ProviderAdapterV2SessionRuntime`, `:782-909`):
  - **Lifecycle flags**: `canResumeAfterRestart?: boolean`, `idleTimeoutMs?: number`, `backgroundTasksEndWithProcess?: true`.
  - **Events**: `events: Stream<ProviderAdapterV2Event, ProviderAdapterV2Error>` (single-consumer raw stream; `ProviderSessionManager` wraps it in a fan-out `subscribeEvents` broadcast).
  - **Threads**: `ensureThread`, `resumeThread`, optional `unloadThread({ providerThread, awaitClosed?, archive? })`, `readThreadSnapshot`, `rollbackThread`, `forkThread`, optional `injectHistory`.
  - **Turns**: `startTurn`, optional `resumeTurn`, optional `compactThread`, `steerTurn`, `interruptTurn`, `respondToRuntimeRequest`.
  - **Live mutations**: optional `applyModelSelection`, optional `applyThreadTitle`.
  - **Background/child work**: optional `hasPendingBackgroundWork`, `hasPendingBackgroundWorkForThread(providerThread, { includeSubagents? })`, `stopTask`, `awaitBackgroundTasks`, `stopSubagent`, `nativeTurnKept`.
  - **MCP Apps / Auth**: optional `mcpApps` (`listTools`, `callTool`, `readResource`), optional `mcpSignIn` (`start`, `complete`, `reconnect`).

### 1.3 `ProviderSessionManagerV2` Lifetimes, Idle Timeouts, and Teardown

Implemented in `apps/server/src/orchestration-v2/ProviderSessionManager.ts`:

- **Open & attach (`open`, `:3680-3890`)**:
  1. Serialized per `providerSessionId` via `KeyedLock` (`sessionOpen`, `:669`, `:3681`).
  2. Verifies `runtimePolicy.cwd` exists as a directory (throws `ProviderWorkspaceMissingError` if missing, `:3684-3696`).
  3. If a session with `providerSessionId` is already live: checks `releaseForLinkedEnvironments`, verifies driver match, enforces `supportsMultipleProviderThreadsPerSession` when a second `threadId` attaches (`:3709-3715`), calls `ensureThreadAttached` (which prepares/reuses MCP credentials and writes `provider-session.attached`), touches activity, and returns `exposedRuntime`.
  4. For a fresh open: calls `prepareMcpSession(threadId, instanceId)` (`:3729`), forks `sessionScope` from parallel `sessionScopes` (`:3617`, `:3741`), calls `portDiscovery.trackAgent()`, clears `agentScope` for the thread, invokes `adapter.openSession(...)` under `installationGate` (`:3751-3773`), wraps the runtime in `decorateRuntime` (`:3808`), publishes the `LiveSessionEntry` with monotonic `openGeneration`, writes `provider-session.attached` under `threadCommands.withLock(threadId)` (aborts & releases if the thread was deleted mid-open, `:3846-3864`), starts `startEventPump` (`:3883`), subscribes to `adapter.retired` via `releaseWhenRetired` (`:3884-3886`), and arms `scheduleIdleRelease` (`:3887`).
- **Thread load-key caching (`decorateRuntime`, `:2995-3085`)**:
  - `ensureThread`, `resumeThread`, and `forkThread` record a serialized `providerThreadLoadKey` (`providerThreadRuntimeKey` + normalized `modelSelection` + `runtimePolicy`, `:461-479`).
  - Subsequent `resumeThread` calls with an identical load key short-circuit without calling `runtime.resumeThread` (`:3056-3064`). Callers invalidate this cache via `forgetLoadedProviderThread` (`:4195-4210`), on failed `startTurn` (`:2974-2978`), or when `provider_thread.updated` reports `status === "error"` (`:3477-3495`).
  - Before a cached hit on a shared runtime, `unloadForLinkedEnvironments` (`:2692-2770`) checks if `linkedEnvironmentsEnabled` toggled and unloads the idle thread so its next load picks up the updated MCP catalog.
- **Busy tracking & turn timeouts (`busyTurn` / `interruptTurn`, `:2912-2984`, `:3147-3166`)**:
  - `startTurn`, `resumeTurn`, and `compactThread` mark `(providerThreadId#runOrdinal)` busy (cancelling the idle timer) until `turn.terminal` arrives in `startEventPump` (`:3459-3464`) or the start call fails (`:2966-2980`).
  - `interruptTurn` is hard-bounded by `PROVIDER_INTERRUPT_TIMEOUT_MS = 15_000` ms (`:103`, `:3152`) → `ProviderAdapterInterruptTimeoutError` (marked `unresponsive: true` by `ProviderTurnControlService.ts:321-331`).
  - `makeRetryStallWatch` (`:3212-3387`) monitors running `error` turn items with `retry` metadata; if the thread stays silent for `15 min + retryDelayMs` (`:121`, `:3372-3375`), T3 interrupts the turn and rewrites its terminal status to `failed` (`retryable: false`).
- **Idle timeouts, pinning, and `unloadThread` (`:97-101`, `:1868-2030`, `:2516-2689`)**:
  - `DEFAULT_IDLE_TIMEOUT_MS = 2 min` (`:97`) when `canResumeAfterRestart` or `supportsNativeResume` is true; otherwise `NO_RESUME_IDLE_TIMEOUT_MS = 30 min` (`:99`, `:678-687`). Adapters may override via `runtime.idleTimeoutMs`.
  - When the idle timer fires (`releaseIfStillIdle`, `:1868-1974`), T3 checks `runtime.hasPendingBackgroundWork`, `portDiscovery.hasAgentServerForThreads`, and undelivered delegated child archives. If pending work exists, release is deferred: indefinitely while `backgroundTasksEndWithProcess === true` or a listening agent server exists (to avoid killing dev servers/background shells), or up to `DEFAULT_MAX_IDLE_PIN_MS = 4 hours` (`:100`, `:1913-1914`), reset on any provider activity (`:1991-1998`).
  - For shared sessions (`supportsMultipleProviderThreadsPerSession: true`), individual threads schedule `unloadIdleThread` (`:2516-2689`), calling `runtime.unloadThread({ providerThread, archive })` with a **10 s** timeout (`UNLOAD_THREAD_TIMEOUT_MS`, `:119`) and emitting `provider-session.detached` (`:1016-1043`, `:2623-2648`).
- **Detach vs Release (`detach`, `:4002-4194`; `releaseEntry`, `:1744-1866`)**:
  - `detach` interrupts active turns on the thread (for shared sessions), awaits `unloadThread({ providerThread: handoff, awaitClosed: true })` (10 s timeout) when handing off a native thread (`:4049-4065`), revokes MCP gateway routes unless held elsewhere, and — for exclusive sessions where `attachedThreadIds.size === 0` — immediately triggers `releaseEntry(..., reason: "manual_shutdown")` (`:4156-4167`).
  - `releaseEntry` removes the entry atomically, ends/fails/interrupts event subscribers, closes `entry.scope` with a **30 s** timeout (`RELEASE_SCOPE_CLOSE_TIMEOUT_MS`, `:101`, `:1710-1742`), writes `provider-session.updated` (`stopped` or `error`), expires/cancels open runtime requests, marks open tool calls/subagents interrupted if `backgroundTasksEndWithProcess`, and finally revokes MCP credentials that are not reserved or held by a replacement session (`:1828-1855`).
  - On server shutdown (`shutdown`, `:3618-3641`), all sessions release concurrently (`reason: "server_shutdown"`), interrupting subscribers rather than failing them so `ProviderRuntimeRecoveryService` owns settlement (`:948-960`). A `SIGINT`/`SIGTERM` flag drops post-signal events (`:650-664`, `:3397`).

### 1.4 Transition Policy: Model Switches, `runtimeMode` Switches, and Provider Switches

`decideProviderSessionTransition` (`apps/server/src/orchestration-v2/ProviderSessionTransitionPolicy.ts:32-88`) and `ProviderSwitchService` (`apps/server/src/orchestration-v2/ProviderSwitchService.ts:64-181`):

| Trigger | Transition Decision | Behavior |
|---|---|---|
| Target instance unavailable / disabled | `reject` | Fails switch plan. |
| `current === null` or `driver` changed or `continuationIdentity.continuationKey` differs | `create_with_handoff` | Releases old sessions from other instances; builds a `ContextHandoff` (native `injectHistory` or inline summary) for the new provider thread. |
| `instanceId` changed (same continuation key), **`runtimeMode` changed**, or **`workspace` changed** | **`restart_and_resume`** | Releases the current `providerSessionId` and opens a fresh session resuming the native thread (`:73-75`). Note: even if a provider advertises `supportsRuntimeModeSwitchInSession`, `ProviderSessionTransitionPolicy.ts:73-75` returns `restart_and_resume` when `runtimeMode` changes across turns/policy checks! |
| Same instance, `modelSelection` changed | Delegated to `adapter.planSelectionTransition` | `apply_on_next_turn` → `switch_model_in_session` (plus live `ProviderTurnControlService.applyModelSelection` if a turn is running, `ProviderTurnControlService.ts:246-265`); `restart_session` → `restart_and_resume`; `create_with_handoff` → handoff; `reject` → error. |
| Only `interactionMode` changed (`default` ↔ `plan`) | `reuse` | Applied on the next turn without restarting (`:86-87`). |

### 1.5 Crash Recovery & Restart Reconciliation

Implemented in `ProviderSessionManager.ts:3539-3582` (runtime crash) and `ProviderRuntimeRecoveryService.ts:176-800+` (server restart/shutdown):

- **Subprocess crash while server stays up**: `startEventPump` exits. Unless `stoppedByProvider && Exit.isSuccess(exit)` (which performs a graceful `manual_shutdown` release), `ProviderSessionManager` logs `orchestration-v2.provider-session-runtime-failed` and calls `releaseEntry(..., reason: "runtime_error", eventStreamCause)` (`:3549-3580`), failing active run subscribers and surfacing a bounded `lastError` banner.
- **Server restart / shutdown reconciliation (`ProviderRuntimeRecoveryService.ts`)**:
  - `rewindUnacceptedRuns` (`:203-253`): A run is marked `running` before provider acceptance; if no `providerTurn` exists for any attempt of that run, recovery rewinds it to `starting` (`startedAt: null`).
  - Unstarted user prompts move to `status: "queued", queueHeld: true` so the user can review/resend (`:443-446`, `:583-607`). Unattended MCP/scheduled prompts are automatically re-enqueued via `EffectOutbox` up to `MAX_RESENDS = 3` (`:62`, `:447-503`).
  - Active `live` `user_input` questions convert to `responseCapability: { type: "message" }` so the user can still answer by sending a message (`:297-320`, `:666-675`); all other pending live runtime requests (approvals) are marked `expired` (startup) or `cancelled` (shutdown) (`:676-693`).
  - `app_owned` delegated subagents stay open across restarts because child threads reconcile independently (`:116-130`, `:322-328`).
  - Cut `provider_native` subagents and waiting background commands are recorded as `OrchestrationV2RestartCancelledBackgroundWork` so the next continuation turn tells the agent what was interrupted (`:345-395`, `:795-800`).
  - Unsettled stopped turns: on next `startTurn`, `ProviderTurnStartService` consults optional `runtime.nativeTurnKept({ providerThread, nativeTurnId })` (`ProviderAdapter.ts:815-818`, `ProviderTurnStartService.ts:208-243`) to detect whether the provider dropped a cancelled turn's prompt before persisting it.

---

## 2. Ephemeral T3 HTTP MCP Bridge & Instruction Injection

### 2.1 Transport, Endpoint, and Bearer Authentication

- **Endpoint**: Mounted on T3 Code's HTTP server at `/mcp` (`MCP_HTTP_PATH`), using Effect's `McpServer.layerHttp` supporting Streamable HTTP protocols `2025-06-18` (fallback) and `2026-07-28`, with `allowSessionTermination: true` (`apps/server/src/mcp/McpHttpServer.ts:204`, `:1657-1665`). `McpSessionRegistry` derives the loopback URL `http://<host>:<port>/mcp` (defaulting unspecified addresses to `127.0.0.1`, `apps/server/src/mcp/McpSessionRegistry.ts:86-90`, `:113-115`).
- **Browser Origin guard**: Any request with an `Origin` header is immediately rejected with `403` before auth (`McpHttpServer.ts:452`).
- **Credential issuance & liveness (`McpSessionRegistry.ts:74-201`)**:
  - `issue(...)` mints a UUIDv4 `providerSessionId` (the credential/namespace ID) and 32 cryptographically random bytes encoded as `base64url` (`Authorization: Bearer <rawToken>`). Only the SHA-256 hex digest is stored in memory (`:117-127`, `:148-164`).
  - Scoped to `{ environmentId, requestNamespace: providerSessionId, thread: { threadId, providerSessionId, providerInstanceId, subagent }, capabilities }`.
  - Default capabilities: `orchestration`, `worktree`, `pull-requests`, `issues`; conditionally adds `preview` (browser access), `device`, and `background-wait` (only when `adapter.getCapabilities().tools.supportsBackgroundWait === true`, `ProviderSessionManager.ts:769-781`).
  - **24-hour dual-clock liveness window** (`DEFAULT_LIVENESS_WINDOW_MS = 24 * 60 * 60 * 1000`, `:74`): tracks both `wallMs` and `monotonicMs`, taking `Math.max(wallDelta, monoDelta)` (`:81-84`). Idle tokens flip `expired: true` and return `401` (with `offerOAuth: false` for bare provider tokens lacking `.`, so launched agents never pop an OAuth browser, `McpHttpServer.ts:135-166`, `:238`, `:414`). A trusted provider turn can revive an expired credential via `touch(threadId)` (`McpSessionRegistry.ts:188-201`).
- **Credential reuse & reservation (`ProviderSessionManager.ts:689-899`)**:
  - `prepareMcpSession` is serialized per `threadId` (`mcpPrepareLock`, `:750`). If an existing credential in `McpProviderSessions` resolves and matches `(threadId, providerInstanceId, preview, device, background-wait, subagent)`, **T3 reuses the same bearer token** and only refreshes `tools` (user MCP servers & disabled skills) + `McpGateway` routes (`:786-838`).
  - A reservation map (`mcpCredentialReservations`, `:694-711`) prevents a concurrent session release from revoking a credential that an opening ACP/OpenCode/Pike session is actively consuming.
  - On revocation (`clearMcpSession`, `:878-899`), T3 revokes by `mcpCredentialId` only when no other live session holds or reserves that credential (`:1832-1855`).

### 2.2 Server-Side Tool Deferral (`t3-tool-exposure`, `tool_search`, `tool_call`) and `t3-direct-tools`

Defined in `packages/provider-core/src/server/mcpSession.ts:9-30`, `apps/server/src/mcp/McpToolExposure.ts:1-157`, and `apps/server/src/mcp/McpHttpServer.ts:1730-1888`:

| Header | Value | `tools/list` Response | Discovery & Execution Flow |
|---|---|---|---|
| *(absent)* | — | All enabled T3 tools (excluding `tool_search` and `tool_call`) | Client handles deferral natively (Claude `ToolSearch`, Pi extension `exposure: "deferred"`, or **Pike's native `Tool Exposure` + `tool_search`**). |
| `t3-tool-exposure` | `deferred` | Core 4 only: `orchestrator_capabilities`, `delegate_task`, `task_status`, `tool_search` — plus any tools previously discovered in this `providerSessionId` (`McpToolExposure.ts:9-14`, `:152-155`). | Model calls `tool_search({ query })` → server scores tools (exact name `+100`, substring `+3`, description `+1`, top 10), adds them to the session's `loaded` set (LRU-capped at 256 sessions), and emits `notifications/tools/list_changed` (`:54-67`, `:143-150`). Requires client to re-fetch `tools/list` mid-session. |
| `t3-tool-exposure` | `deferred-proxy` | Fixed 5 tools: `orchestrator_capabilities`, `delegate_task`, `task_status`, `tool_search`, `tool_call` (`McpToolExposure.ts:16`, `:152-154`). | For clients that freeze tool declarations per turn (e.g., Antigravity). `tool_search` returns full `inputSchema` inline (capped at `8_000` UTF-8 bytes, `:20`, `:116-142`); model executes via `tool_call({ name, arguments })`, which dispatches directly on `McpServer` preserving image results and returning expected `inputSchema` on `InvalidParams` (`McpHttpServer.ts:1730-1851`). |
| `t3-direct-tools` | `1` | Only `["t3_thread_wait", "delegate_task"]` (`mcpSession.ts:17-21`, `McpHttpServer.ts:1866-1872`). | Used exclusively by Codex's second registration (`t3-code-direct`) with `omit_tools_from: ["code_mode", "deferred"]` so blocking waits/delegations stay direct calls outside Codex Code Mode (`CodexAdapterV2.ts:1820-1834`). |

> **Important invariant (`McpHttpServer.ts:1856`)**: `layerDeferredListing` only filters `tools/list` (`if (method !== "tools/list") return true`). **`tools/call` is never gated by `isListed`** — a tool can be called directly as soon as the model knows its name and schema.

### 2.3 `McpProviderSessions` Side-Channels

`packages/provider-core/src/server/McpProviderSessions.ts:72-505` is more than a config store; it holds per-thread in-process coordination bridges between T3's MCP HTTP handlers and provider adapters:

1. **Config & User Tools (`McpProviderSessionConfig`, `mcpSession.ts:55-75`)**: `endpoint`, `authorizationHeader`, `browserToolsAvailable`, `capabilities`, `agentDeviceEnvironment` (PATH shim for `agent-device`), `hasPendingWake` (checked by Claude's `Stop` hook so native goals don't loop while waiting for delegated children), `tools: { servers, disabledSkills, fingerprint }`, and `gatewaySignInRequired`.
2. **HTML Render & Tool-Result Recovery (`recordHtmlRender`/`takeHtmlRender`, `recordToolResult`/`takeToolResult`, `recoversToolResultImages`)**: Keeps up to 64 results / 32 MiB per thread keyed by `(canonicalTool, sha256(stableStringify(input)))` with per-turn epochs (`:17-21`, `:206-249`, `:372-431`) so adapters whose wire protocol strips image bytes or truncates `html_render` payloads (like ACP) can recover full outputs for UI display.
3. **T3 Approval Elicitation Correlation (`recordApprovalRequest`, `findApprovalRequest`, `showsApprovalRequests`, `answerApprovalRequests`, `takeApprovalRequest`)**: Allows Codex and Claude adapters (`CodexAdapterV2.ts:2268`, `:6879`, `:6947`; `ClaudeAdapterV2.ts:6523`, `:14353`, `:14461`) to recognize MCP elicitation requests originating from T3's own tools and report the user's in-app decision directly back to T3.

### 2.4 How Each Provider Consumes T3 MCP & Injects Instructions

| Provider | MCP Transport & Registration | Tool Deferral Mode | System / Orchestration / Runtime Instruction Injection |
|---|---|---|---|
| **Codex** (`CodexAdapterV2.ts:1771-1878`, `CodexDeveloperInstructions.ts:41-62`) | Per-thread `config` passed on `thread/start`, `thread/resume`, `thread/fork`: native HTTP `mcp_servers.t3-code` (`url`, `http_headers: { Authorization }`, `disabled_tools: ["t3_thread_wait", "delegate_task"]`) + `mcp_servers.t3-code-direct` (`t3-direct-tools: "1"`, `omit_tools_from: ["code_mode", "deferred"]`) + user `mcp_servers.<name>` + `skills.config` for `disabledSkills`. Sets `T3CODE_THREAD_ID` via `shell_environment_policy.set`. | Codex native deferral + Code Mode exclusion for direct pair. | `V2TurnStartParams.additionalContext` (`kind: "application"`), split into numbered sections (`t3_code_orchestration_01..03`, `t3_code_runtime`, `t3_code_tools`) each kept **< 4,000 bytes** because Codex silently truncates entries > 1,000 tokens (`CodexDeveloperInstructions.ts:11-12`, `:49-61`). |
| **Claude** (`ClaudeAdapterV2.ts:2863-2893`, `:3025-3070`) | SDK `query()` options `mcpServers["t3-code"] = { type: "http", url, headers: { Authorization }, timeout }` + user `mcpServers` + `allowedTools` wildcard (`mcp__t3-code__*` or read-only subset in read-only sandbox) + `sdkSettings.skillOverrides` (`"off"`). | Claude native `ToolSearch` (no `t3-tool-exposure` header). | `systemPrompt: { type: "preset", preset: "claude_code", append: ... }` containing `buildRuntimeInstructions` + `T3_CODE_ORCHESTRATION_INSTRUCTIONS` + `CLAUDE_BACKGROUND_WAIT_INSTRUCTIONS` + `CLAUDE_SEND_TO_USER_INSTRUCTIONS` + `T3_CODE_DEVICE_TOOL_INSTRUCTIONS_WITH_TOOL_SEARCH`. Also attaches `SubagentStart` hook for device instructions and `Stop` hook for `hasPendingWake`. |
| **PiDriver** (`packages/provider-pi/src/server/mcpInjection.ts:231-328`, `mcpExtensionSource.ts:487-671`, `adapter.ts:505-558`) | Materializes `pi-t3-mcp-extension.ts` into `providerStatusCacheDir`, launches `pi --mode rpc --extension <path>` with env `T3_MCP_URL`, `T3_MCP_BEARER_TOKEN`, `T3_PI_RUNTIME_MODE`, `T3CODE_THREAD_ID` (scrubbing inherited tokens). The extension runs a built-in Streamable HTTP JSON-RPC client directly to `T3_MCP_URL`. | Extension fetches full `tools/list` (no deferral header), registers `mcp__t3-code__<name>` with native `exposure: "direct"` (core 3: `orchestrator_capabilities`, `delegate_task`, `task_status`) or `"deferred"` (all others, discovered via `tool_search`). Registers hidden `mcp__t3_code__<name>` aliases (`model-only`, `prepareLoadout: hiddenDeclarations`) and explicitly keeps them active once `tool_search` loads a tool **so prompt-head tool declarations never mutate mid-session and break KV cache** (`mcpExtensionSource.ts:612-627`)! | `before_agent_start` hook injects `ORCHESTRATION_INSTRUCTIONS + PULL_REQUEST_LINKING_INSTRUCTIONS` into `event.systemPromptOptions.sections.t3_code_orchestration` (or appends to `event.systemPrompt` if `forceSystemPrompt` is set, `:660-670`), preserving leading `/slash` commands. |
| **ACP** (`packages/provider-acp/src/server/adapter.ts:1292-1366`, `:11014-11108`, `AcpSessionRuntime.ts:2391-2409`, `mcpOverAcpBridge.ts`, `AcpMcpStdioBridge.ts`) | Negotiates 3 transports in priority order (`AcpSessionRuntime.ts:2395-2409`): (1) `mcpCapabilities.acp === true` → `mcpOverAcpBridge` (`{ type: "acp", name: "t3-code", serverId: "t3-code" }`, relays JSON-RPC over ACP to HTTP `/mcp`), (2) `mcpCapabilities.http === true` & `flavor.mcpOverHttp === true` → direct HTTP `{ type: "http", url, headers: [Authorization, t3-tool-exposure] }`, (3) fallback stdio → spawns T3 itself (`ELECTRON_RUN_AS_NODE=1 ... acp-mcp-bridge`, `AcpMcpStdioBridge.ts:213-260`) passing `T3_ACP_MCP_ENDPOINT`, `T3_ACP_MCP_AUTHORIZATION`, `T3_ACP_MCP_TOOL_EXPOSURE`. Also sets `T3_ACP_MCP_NODE` / `T3_ACP_MCP_ENTRYPOINT` for terminal fallback (`acp-mcp-call`). | Flavor-selected: `deferMcpTools: "dynamic"` → `t3-tool-exposure: deferred`; `deferMcpTools: "proxy"` (Antigravity, `AntigravityAdapterV2.ts:284`) → `t3-tool-exposure: deferred-proxy`. | ACP has no standard system/developer prompt field: `t3AcpPromptWithInstructions` (`orchestrationInstructions.ts:87-119`) wraps the first prompt (and resends on mode/tool change or post-compaction) in `<t3_code_instructions>...</t3_code_instructions>\n\n<user_request>...</user_request>`, and appends `buildRuntimeInstructions(...)` as a separate text `ContentBlock` (`adapter.ts:11058-11100`). Antigravity passes `PULL_REQUEST_LINKING_INSTRUCTIONS` via a custom `sessionSystemPromptAppend` `_meta` field (`AntigravityAdapterV2.ts:181`, `:285`). |

### 2.5 Implications for Pike's Session Genesis & Cache Stability (`#132`)

Pike's `GLOSSARY.md` defines **Session Genesis** (freezes directory-independent initial system prompt + declared tool schemas once at session start), **Runtime Context Delta** (mid-session resource/tool activation without mutating the frozen prefix), **Tool Exposure** (`direct`, `deferred`, `model-only`, `hidden`), and **Cache Plan** / **Cache Routing Key** (prefix-shared vs session-isolated).

Comparing the four T3 patterns above reveals a **huge advantage** if Pike integrates via a native RPC/driver rather than generic ACP:
- **No prompt-wrapper pollution**: Unlike ACP (`t3AcpPromptWithInstructions`), Pike can receive T3's orchestration & PR-linking instructions as frozen system prompt sections in **Session Genesis**, while per-run/volatile notes (`<runtime_info>`, `<workspace_folders>`, `appContext`, `agentFeedback`) sit in the uncached system suffix or **Runtime Context Delta** — preserving 100% KV-cache prefix stability across turns and even across fresh sessions sharing the same T3 instruction prefix.
- **Native `Tool Exposure` beats server-side `deferred` / `deferred-proxy`**: Because Pike already has native **Tool Exposure** (`deferred` + `tool_search`) and **MCP Peer**, Pike should **omit** `t3-tool-exposure` (just like Claude and Pi), fetch the full `tools/list` from `http://127.0.0.1:<port>/mcp` via its own HTTP **MCP Peer**, declare only the 3 core tools (`orchestrator_capabilities`, `delegate_task`, `task_status`) as `direct`, and register all remaining `t3-code` tools with `exposure: "deferred"`.
  - Crucially, **avoid `t3-tool-exposure: deferred`** because `notifications/tools/list_changed` mutating the declared tool list mid-session invalidates prompt caches!
  - And **avoid `t3-tool-exposure: deferred-proxy`** because Pike's native `tool_search` activates deferred tools through **Runtime Context Delta** without wrapping calls in a lossy `tool_call` proxy.
- **Credential stability**: Because `ProviderSessionManager` reuses the thread's `McpSessionRegistry` bearer token across restarts/handoffs (`ProviderSessionManager.ts:786-838`), a Pike **Resident Session** only needs to reconnect its `t3-code` **MCP Peer** when `endpoint`, `authorizationHeader`, or `tools.fingerprint` actually changes — and changing only the bearer token does not change tool schemas, so **Session Genesis** stays intact.

---

## 3. Filesystem Checkpoints vs Provider Rollback, Fork, and Snapshot

### 3.1 How T3 Code Owns Filesystem Checkpoints

- **Capability declaration**: Every built-in provider (Codex, Claude, Pi, ACP, OpenCode, Cursor, Muse) sets `checkpoints.appCanCheckpointFilesystem: true` (`packages/contracts/src/orchestrationV2.ts:453-461`). T3 never asks a provider to revert files; T3 manages Git-backed filesystem snapshots itself.
- **Git Ref Layout (`CheckpointService.ts:288-300`, `CheckpointStore.ts:71-117`)**:
  - Refs are stored under `${CHECKPOINT_REFS_PREFIX}/${base64url(sha256(scopeId).slice(0,32))}/ordinal/${ordinalWithinScope}`.
  - Multi-folder / task-folder threads have one `root_run` scope plus one repository scope (`kind: "manual"`, `repositoryPath` set) per tracked Git repo (`CheckpointService.ts:170-196`, `CheckpointCaptureService.ts:127-200`). Nested clones inside another repo are excluded via `nestedScopePaths` (while keeping `.gitmodules` submodules, `CheckpointService.ts:130-167`).
  - **Baseline capture** runs before `startTurn` with a **5 s budget** (`BASELINE_CAPTURE_BUDGET`, `CheckpointService.ts:41`); clean checkouts use a fast `captureHeadCheckpoint` without staging (`CheckpointStore.ts:85-90`).
  - **Turn-end capture** (`CheckpointCaptureService.ts:72-412`) runs asynchronously via `EffectOutbox` after a run settles (`completed`, `interrupted`, or `cancelled`), capturing diffs per scope and emitting `checkpoint.captured`, a `checkpoint` turn item, and `run.updated` (`checkpointId`).
- **Isolation safety (`CheckpointRestoreSafety.ts:21-120`)**:
  - File restoration (`restoreFiles !== false`) is **refused** (`reason: "shared-workspace"`) unless the thread has an isolated `worktreePath` not shared with other active threads or mutating side chats (`isCheckpointRestoreIsolated`). Conversation-only rollback (`restoreFiles: false`) is still allowed on shared workspaces.

### 3.2 Rollback Ordering & Coordination (`CheckpointRollbackService.ts`)

When a user triggers "Edit from here" / rollback (`apps/server/src/orchestration-v2/CheckpointRollbackService.ts:150-620`):

1. Validates target checkpoint (`ready`, or `error`/`missing` when `restoreFiles === false` or linked project folder) and verifies `activeProviderThreadId` and `instanceId` have not changed (`:192-218`).
2. Builds `ProviderAdapterV2RollbackTarget` (`ProviderAdapter.ts:673-685`):
   - `{ type: "thread_start", checkpointId, appRunOrdinal: 0 }` when rewinding to ordinal 0 or an intermediate baseline, OR
   - `{ type: "provider_turn", checkpointId, appRunOrdinal, providerTurn, message? }` when rewinding to a specific turn.
3. Under workspace lease + `withCheckpointRestoreReservation` (if restoring files, `:627-637`), recreates deleted managed worktrees if needed (`:290-350`), verifies `isCheckpointRestoreIsolated`, and resolves repository restore targets (`:352-406`).
4. Opens the provider session (`sessions.open`, `:414-429`).
5. **Calls `session.rollbackThread({ providerThread, target, providerThreadTurns })` FIRST** (`:455-462`) — passing only non-rolled-back turns.
6. **Then restores filesystem checkpoints atomically** via `checkpoints.restore({ targets, scopes })` (`:463-465`), which pre-snapshots every folder so a partial failure rolls back all folders (`CheckpointService.ts:255-266`).
7. Under `threadCommands.withLock(threadId)` (`:467-599`), atomically commits `provider-thread.updated` (from `snapshot.providerThread`), clears discarded inline `context-handoff` deliveries, marks stale checkpoints `"stale"`, supersedes discarded plans, and marks rolled-back runs/nodes `"rolled_back"`.
8. Deletes stale Git checkpoint refs and discards repository snapshots for rolled-back ordinals (`:604-619`).

### 3.3 Provider Rollback, Fork, Snapshot, and `injectHistory` Comparison

| Mechanism | Codex (`CodexAdapterV2.ts`) | Claude (`ClaudeAdapterV2.ts`) | Pi (`provider-pi/adapter.ts`) | ACP (`provider-acp/adapter.ts`) |
|---|---|---|---|---|
| **`rollbackThread`** | Stops any running native subagents first (`:10029-10122`), ensures thread loaded, then calls `thread/turns/list` (desc) + `thread/revert({ threadId, beforeTurnId })` (`CodexThreadRevert.ts:53-126`). Idempotent on retry when keyed by `keptTurnId`. | Closes live query (`:16861`). For `thread_start`, allocates a brand-new `sessionId` (`:16867-16890`). Otherwise sets `nativeConversationHeadRef` (`strength: "weak"`) to `resumeSessionAt` message UUID so the next query resumes at that head (`:16892-16915`). | **Branched JSONL tree pattern (`:3975-4375`)**: ensures session loaded, locates boundary/target entry ID in JSONL tree (`get_entries` / `switch_session`), verifies ancestry via `walkPiBranch`, and forks/switches to the retained head entry so abandoned turns remain off the active branch. | **Non-truncating**: starts a replacement ACP runtime + fresh `sessionId` (`:13172-13213`). On next turn, `ProviderTurnStartService.nativeSessionMissesKeptTurns` (`:307-349`) detects the new native ID and delivers a `ContextHandoff` with kept turns! |
| **`forkThread` & `canForkFromTurn`** | `canForkFromTurn: true` (`:381`). Calls `thread/fork({ threadId, excludeTurns: true, lastTurnId? })` (`:10188-10209`); falls back to `revertCodexThread` if `rollbackTurnCount > 0` (`:10234-10250`). Unarchives archived source threads automatically (`:10214-10218`). | `canForkFromTurn: true` (`:718`). Closes live query, calls SDK `forkSession({ sessionId, options: { upToMessageId } })` (`:16940-16953`). | `canForkFromTurn: true` (`:123`). Computes `PiForkBoundary` entry ID from `providerTurnId`, calls `forkSessionIntoCwd(sourceFile, boundary)` (which forks the JSONL tree at that entry into a new session file), and registers the target thread (`:4381-4464`). | `canForkFromTurn: false` by default (`:1010`), only `true` if flavor supports turn-meta and agent negotiates `session/fork` (`:1167`). Calls `runtime.forkSession(sourceSessionId, mcpActivation, forkMeta)` (`:13226-13297`). |
| **`readThreadSnapshot`** | Calls `thread/read({ threadId, includeTurns: true })` (`:9961-9982`). Returns `providerPayload` (empty `messages`). | Unimplemented — fails with `ProviderAdapterReadThreadSnapshotError` (`:16842-16849`). | Calls RPC `get_messages` (active branch only, never `get_entries`, so abandoned branches never leak into handoffs, `:3911-3962`) and projects `user`/`assistant` messages. | Calls `runtime.loadSession(sessionId)` and returns replayed `messages` + `reasoningMessageIds` (`:13099-13158`). Used by `AgentSessionImporter.ts:569`. |
| **`injectHistory`** | **Implemented** (`:9062-9087`): calls `thread/inject_items({ threadId, items })`. Returns `false` only on JSON-RPC `-32601` (method not found); other errors fail because delivery is ambiguous (`ContextHandoffDelivery.ts:132-151`). | Undefined → falls back to inline handoff text prepended to user prompt (`withInlineContext`). | Undefined → falls back to inline handoff. | Undefined → falls back to inline handoff. |

### 3.4 Context Handoff Delivery Invariant (`ContextHandoffDelivery.ts`)

When switching providers, recovering from a non-truncating rollback, or forking across providers (`apps/server/src/orchestration-v2/ContextHandoffDelivery.ts:33-166`):
- Handoffs are tracked per `nativeThreadId` with `delivery.status ∈ { "pending", "injected", "inline" }`.
- If the target adapter implements `injectHistory`, T3 persists `"pending"` **before** calling `injectHistory` and `"injected"` **after** (`:142-150`). If a retry sees `"pending"` for the same `nativeThreadId`, T3 raises `ContextHandoffDeliveryUncertainError` (`:133-141`, `:168-175`) forcing a fresh native thread so history is never silently duplicated.
- If `injectHistory` is absent or returns `false`, T3 renders history inline ahead of the user message (`withInlineContext`, `:29-30`, `:160`), except on `/slash` commands or `/compact` where inline delivery is deferred (`deferInline: true`, `:154-158`; `ProviderTurnStartService.ts:1294-1305`).

> **Direct win for Pike**: Pike's **Conversation History** is already a branched tree of **Conversation Records** in an append-only JSONL **Session Store** (`GLOSSARY.md:239-248`) with active branch cursor + fork/clone! That maps 1:1 to:
> - `canRollbackThread: true`, `providerCanRollbackConversation: true` (move/branch cursor to target turn's record ID — zero lossy summary handoffs),
> - `canForkThread: true`, `canForkFromTurn: true`, `canForkWhileSourceRunning: true` (clone/fork JSONL up to a completed turn's record ID without disturbing an in-flight turn),
> - `canReadThreadSnapshot: true` (project active branch records from **Session Store** / **Read Model**),
> - Optional `injectHistory` (append synthetic historical **Conversation Records** into a new session so cross-provider handoffs into Pike don't pollute the user's first prompt!).

---

## 4. Background Tasks, Subagents / Child Work, and `textGeneration`

### 4.1 Two Distinct Child-Work Models

T3 Code separates child work by `OrchestrationV2Subagent.origin` (`packages/contracts/src/orchestrationV2.ts:1113-1155`):

1. **`origin: "app_owned"` (T3 Orchestrator Delegation)**:
   - Created when an agent calls T3's `delegate_task` MCP tool (`apps/server/src/mcp/OrchestratorMcpService.ts`).
   - Spawns a full child `OrchestrationV2AppThread` (`lineage.relationshipToParent = "subagent"`, `forkedFrom = { type: "node", nodeId }`, `subagentProjection.ts:54-106`) — optionally on a different provider/model, in an isolated git worktree (`isolation: "worktree"`), or on a linked remote machine (`remoteChild`).
   - Survives server restarts independently (`ProviderRuntimeRecoveryService.ts:116-130`, `:322-328`).
   - When child runs reach terminal states, `ProviderContinuationService` (`apps/server/src/orchestration-v2/ProviderContinuationService.ts:22-27`, `:163-239`) wakes the parent thread by dispatching a server-authored continuation message (`"Delegated task <id> reached a terminal state. Use task_status with taskId <id> to read the result."`, `dispatchMode: { type: "queue_after_active" }`, exponential retry 100 ms–5 s on failure).

2. **`origin: "provider_native"` (Provider-Internal Subagents & Background Tasks)**:
   - Emitted by the provider adapter over `ProviderAdapterV2Event`:
     - `subagent.updated` (`ProviderAdapter.ts:148-151`): carries full `OrchestrationV2Subagent` snapshot (`id`, `threadId`, `runId`, `parentNodeId`, `origin: "provider_native"`, `providerThreadId`, `childThreadId`, `nativeTaskRef`, `prompt`, `title`, `model`, `status`, `progress?`, `result`, `startedAt`, `completedAt`, `updatedAt`).
     - Paired with a `turn_item.updated` of `type: "subagent"` (`CodexAdapterV2.ts:3625-3658`) for timeline rendering.
     - `provider_thread.updated` (`ProviderAdapter.ts:114-122`): carries `providerThread.pendingBackgroundTasks` (array of `OrchestrationV2PendingBackgroundTask`: `kind ∈ { "subagent", "command", "monitor", "background_task" }`, `taskId`, `command?`, `itemId?`, `description?`, `parentTaskId?`, `nativeItemId?`, `runId?`, `awaited?: true`, `packages/contracts/src/orchestrationV2.ts:1260-1300`) plus `pendingBackgroundWork?: boolean` and `sessionScoped?: boolean`.
     - `background_work.updated` (`ProviderAdapter.ts:177-182`): `{ providerTurnId, pending: boolean }` — **must be emitted before `turn.terminal` and cleared only after the final covered projection** so `RunExecutionService` keeps the run event subscription open until background work finishes (`RunExecutionService.ts:2026-2032`).
     - `background_work.lost` (`ProviderAdapter.ts:184-190`): `{ threadId, providerThreadId, tasks }` — emitted if a child process dies under a live session; `ProviderSessionManager` persists a restart/lost-work note for the next turn (`ProviderSessionManager.ts:3403-3421`).
     - Provider-initiated continuations: adapters offer to `ProviderContinuationRequests` (`ProviderContinuationService.ts:240-293`), dispatching either `creationSource: "provider"` (buffered wake) or `creationSource: "server"` (`delivery: "message_text"`).

### 4.2 Provider Implementations of Subagents & Background Control

| Control / Feature | Codex (`CodexAdapterV2.ts`) | Claude (`ClaudeAdapterV2.ts`) | Antigravity / ACP (`AntigravityChildWork.ts`, `AntigravityAdapterV2.ts`, `provider-acp/adapter.ts`) |
|---|---|---|---|
| **Native subagent events** | Native multi-agent collab threads (`spawn_agent`): maps each child thread to `CodexSubagentThreadContext`, emits `subagent.updated` + `turn_item.updated` (`:3585-3659`), streams child items as `progress` lines (`:3662-3675`). | Native `Agent` tool / SDK task lifecycle: tracks `sessionSubagentsByTaskId`, emits `subagent.updated` + `pendingBackgroundTasks` roster updates, tails task output (`ClaudeTaskOutputTail.ts`). | **Disk-scraping workaround (`AntigravityChildWork.ts:1-1821`)**: `agy acp` does not emit child session IDs or completion events over ACP. T3 reads Antigravity's read-only SQLite trajectory DB (decoding `exa.cortex_pb` protobuf fields `STEP_INVOKE_SUBAGENT = 143`, `INVOKE_SPECS = 9`, `INVOKE_RESULTS = 10`), parent/child inbox JSON files, swarm `members.json`, and child `transcript.jsonl` to synthesize `readAntigravityChildrenAtWork`, `readAntigravityDetachedChildrenAtWork`, `readAntigravitySubagentTranscript`, and `readAntigravityPendingReply`. |
| **`stopSubagent`** | *(Not exposed as `stopSubagent`; `rollbackThread` directly interrupts running child turns via `turn/interrupt` and kills child unified exec terminals, `:10032-10099`.)* | **Implemented (`:16729-16775`)**: guards against stale `requestedAt` (so a delayed stop never kills a resumed task), creates a `Deferred<ProviderAdapterV2SubagentOutcome>`, calls `query.stopTask(nativeTaskId)`, and returns the confirmed terminal outcome. | *(Not implemented; native children are read-only, `AntigravityAdapterV2.ts:124`.)* |
| **`stopTask`** | *(Not implemented on runtime.)* | **Implemented (`:2254-2264`, `:16681-16692`)**: forwards `query.stopTask(taskId)` for background shells/workflows. | *(Not implemented.)* |
| **`awaitBackgroundTasks` (`t3_background_wait` MCP tool)** | *(Not implemented.)* | **Implemented (`:16693-16727`)**: matches `taskIds` against `pendingBackgroundTasksByNativeThread`, marks/unmarks them in `awaitedBackgroundTasksByNativeThread`, and emits a roster update so T3 holds the thread in Waiting only for `awaited: true` commands (distinguishing a build wait from a dev server!). | **Implemented in `provider-acp/adapter.ts:12660-12695`** for Antigravity (`supportsBackgroundWait: true`): toggles `unawaitedToolCallIds` on running outliving tools (`antigravityToolOutlivesPrompt`) and rearms deferred turn finalization. |

> **Direct fit for Pike's Background Jobs**: Pike already distinguishes **Settled** (no active **Prompt Run** or queued message, input unlocked while **Background Jobs** run) from **Quiescent** (no active **Prompt Run**, no queued messages, and no **Background Jobs** running; `GLOSSARY.md:139-145`, `:189-191`). Mapping Pike's **Background Jobs** directly onto `OrchestrationV2PendingBackgroundTask` (`kind: "command"`) + `background_work.updated` + `stopTask` + `awaitBackgroundTasks` + `hasPendingBackgroundWork` (and setting `backgroundTasksEndWithProcess: true` when jobs live in the session process, or `false` if hosted in a **Resident Daemon**) gives T3 Code exact visibility into detached shell jobs with zero disk scraping!

### 4.3 `textGeneration` Architecture & Callers

- **Contract (`packages/provider-core/src/server/textGeneration.ts:15-148`)**: `ProviderTextGeneration` defines 6 structured operations:
  1. `generateThreadTitle` (`ThreadTitleRegenerationService.ts:227`, `ThreadLaunchService.ts:704`) — initial title + regenerate title (with fork lineage context & PR/issue link context).
  2. `generateBranchName` (`ThreadLaunchService.ts:704`) — worktree branch naming with `responseTimeout`.
  3. `generateCommitMessage` (`GitManager.ts:2837`) — staged diff → `{ subject, body, branch? }`.
  4. `generatePrContent` (`GitManager.ts:3198`) — commits + diff + thread context → `{ title, body }`.
  5. `generateTranscriptionPostProcessing` (`speech/postProcessing.ts:44`) — voice dictation cleanup → `{ transcription }`.
  6. `generateReviewGuide` (`PullRequestReviewGuideService.ts:404`) — requires `investigate: { timeoutMs: 15 min, projectCwd }` with guaranteed read-only checkout tools; currently restricted to `INVESTIGATING_DRIVERS = Set(["codex", "claudeAgent"])` (`apps/server/src/textGeneration/TextGeneration.ts:71`).
- **Central router & fallback (`apps/server/src/textGeneration/TextGeneration.ts:74-244`)**:
  - Checks standalone `TextGenerators` first (direct API runners), except for `generateReviewGuide` which needs a coding agent (`:89-99`).
  - If the configured `modelSelection` is disabled, text-generation-incapable, errored/unauthenticated, or has an exhausted usage window (`:109-118`), falls back to another healthy enabled instance first, then another model on the same instance (`:130-154`).
  - Executes under `installationGate.execute(selection.instanceId, ...)` (`:169-174`).
- **Shared runner wrapper (`packages/provider-core/src/server/textGenerationOperations.ts:54-244`)**:
  - `fromRunner(name, runner)` handles prompt construction, `responseTimeout`, `extractJsonObject` + Effect Schema decoding (`decodeJsonReply`), and title/subject/branch sanitization.
  - `withoutInvestigation(provider, runner)` rejects `request.investigate` cleanly (`:58-63`).
- **How providers implement it**:
  - **Codex (`CodexTextGeneration.ts:41-91`)**: Spawns ephemeral `codex exec` with `--thread-source <op>`, disables plugins/connectors/apps and all MCP servers, passes JSON schema output flag, 180 s timeout.
  - **Claude (`ClaudeTextGeneration.ts:45-120`)**: Spawns ephemeral `claude -p` with `--no-session-persistence`, JSON schema output; for `investigate`, locks to `Read,Grep,Glob,Bash(git diff/log/show)` in `dontAsk` mode with explicit deny rules for `git * --output/-o`.
  - **Pi (`packages/provider-pi/src/server/textGeneration.ts:43-198`)**: Spawns short-lived `pi --mode rpc --no-session --offline --no-extensions --no-tools` (so background helpers can never mutate the workspace or rotate OAuth tokens mid-stop), calls `set_model`, `set_thinking_level`, `prompt`, waits for `agent_settled`, calls `get_last_assistant_text`, and decodes JSON via `decodeJsonReply`. 180 s timeout.
  - **Antigravity (`AntigravityTextGeneration.ts:72-160`)**: Refuses to run if `hooks.json` or `mcp_config.json` is non-empty (because global hooks/MCP could run before tool denial), spawns an ACP session in an empty temp directory, and cleans up session files afterward.

---

## 5. Actionable Inputs for Downstream Decisions

### For `#130` (Wire Protocol, Transport, and Resident Daemon Attachment Model)
1. **Shared vs Exclusive session choice**: `ProviderSessionManagerV2` cleanly supports **both** exclusive per-thread processes (`supportsMultipleProviderThreadsPerSession: false`, e.g., `PiDriver` / `AcpSessionRuntime`) and multi-thread shared servers (`supportsMultipleProviderThreadsPerSession: true`, e.g., Codex app-server).
   - If T3 attaches to Pike's **Resident Daemon** (or spawns a shared Pike host), setting `supportsMultipleProviderThreadsPerSession: true` + implementing `unloadThread({ providerThread, awaitClosed, archive })` gives per-thread idle eviction (2 min default), instant warm reuse across threads, and zero startup tax — while still allowing T3's `ProviderSessionManager` to keep a thread pinned when `hasPendingBackgroundWorkForThread` is true.
   - Note Pike's `GLOSSARY.md:267-273` (**Resident Session** has single-client exclusive attachment; **Daemon Routing** never spawns an implicit background daemon): T3's `ProviderAdapterV2` would either connect to an explicit T3-managed Pike daemon/server scope (bound to `Scope.Scope`) or spawn one Pike subprocess per session.
2. **Transition & interrupt invariants to build into the protocol**:
   - `runtimeMode` / `workspace` changes trigger `restart_and_resume` in `ProviderSessionTransitionPolicy.ts:73-75` — so fast session resume (`resumeThread` from **Session Locator** `.jsonl`) is mandatory.
   - `interruptTurn` must confirm stop within **15 s** (`PROVIDER_INTERRUPT_TIMEOUT_MS`), and `Scope.close` must cleanly terminate within **30 s** (and fit the desktop launcher's **5 s** shutdown deadline across up to 15 sessions, `ProviderSessionManager.ts:3616`).
   - Emit `turn.terminal` with `threadDisposition: "reusable" | "broken"` and `promptDropped?: true`; optionally expose `nativeTurnKept` so restart recovery knows whether a cut turn persisted.
   - Emit `command_output.delta` for streaming shell output (bypasses SQLite persistence in `ProviderSessionManager.ts:3399-3401`).

### For `#132` (Ephemeral HTTP MCP Injection & Session Genesis Cache Stability)
1. **Use Pike's native HTTP MCP Peer + native Tool Exposure**:
   - Pass `{ endpoint, authorizationHeader }` (plus user `McpProviderSessionTools.servers` & `disabledSkills`) at session open/thread attach.
   - **Do NOT send `t3-tool-exposure: deferred`** (mutates tool declarations mid-session via `list_changed`, breaking KV cache) and **do NOT send `t3-tool-exposure: deferred-proxy`** (unnecessary `tool_call` wrapper).
   - Fetch full `tools/list` once from `/mcp`, mark `orchestrator_capabilities`, `delegate_task`, `task_status` as `direct`, and mark all other `t3-code` tools as `deferred` via Pike's **Tool Exposure** (the same 3-tool direct split used in `packages/provider-pi/src/server/mcpExtensionSource.ts:502-543`, minus the alias workaround).
2. **Separate frozen vs volatile instructions**:
   - Place `T3_CODE_ORCHESTRATION_INSTRUCTIONS` + `PULL_REQUEST_LINKING_INSTRUCTIONS` (and conditional browser/device sections) into Pike's frozen **Session Genesis** system prompt.
   - Place `buildRuntimeInstructions` (`<runtime_info>`, `<workspace_folders>`, `agentFeedback`) and `turnInput.appContext` into Pike's uncached system suffix / **Runtime Context Delta** so model/effort/workspace/feedback updates never invalidate the frozen prefix cache.
3. **Handle credential reuse & fingerprint drift**:
   - Compare `mcpSession.authorizationHeader`, `endpoint`, and `mcpSession.tools.fingerprint` on thread resume/turn start; reconnect the HTTP **MCP Peer** in place if only the bearer token rotated (preserving **Session Genesis**).

### For Session-Lifecycle, Checkpoint, & Child-Work Fog Areas
1. **Checkpoints & Fork**: Leave `appCanCheckpointFilesystem: true` (T3 owns Git refs). Implement `rollbackThread`, `forkThread` (`canForkFromTurn: true`, `canForkWhileSourceRunning: true`), `readThreadSnapshot`, and `injectHistory` directly on Pike's branched JSONL **Session Store** so Pike matches or exceeds Codex + Pi on every thread-tree operation.
2. **Background Jobs**: Expose Pike's **Background Jobs** through `pendingBackgroundTasks` (`kind: "command"`), `background_work.updated`, `hasPendingBackgroundWorkForThread`, `stopTask`, and `awaitBackgroundTasks` (`supportsBackgroundWait: true`) — giving Pike first-class `t3_background_wait` support without any Antigravity-style disk scraping.
3. **`textGeneration`**: Expose a lightweight `--no-session --no-tools` (or equivalent RPC mode) structured JSON path in Pike to power `ProviderTextGeneration` (`generateThreadTitle`, `generateBranchName`, `generateCommitMessage`, `generatePrContent`, `generateTranscriptionPostProcessing`), plus optional read-only mode if Pike wants to join `INVESTIGATING_DRIVERS` for `generateReviewGuide`.
