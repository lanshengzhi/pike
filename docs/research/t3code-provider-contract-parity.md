# T3 Code First-Class Provider Contract & Flagship Driver Parity Matrix

> **Research Ticket**: `lanshengzhi/pike#126` (Parent Map: `#125` — *Make Pike the best-fit T3 Code provider*)  
> **Primary Source Snapshot**: `/home/lansy/Work/github/coding-agent/t3code` at commit `6e864a17b2`  
> **Terminology Note**: This document distinguishes **T3 Code Provider** (`ProviderDriver` / `ProviderInstance` / `ProviderAdapterV2` in `t3code`) from **Pike's upstream Provider Adapter** (the internal streaming wire-protocol seam inside Pike's **Model Runtime**, per `GLOSSARY.md`). All Pike runtime concepts use canonical terms from `GLOSSARY.md`.

---

## 1. Executive Summary & Takeaways for Downstream Decisions

T3 Code's provider architecture cleanly decouples standalone provider packages (`packages/provider-*`) from `apps/server` and `packages/client-runtime` via three contracts:

1. **Lifecycle & Discovery (`ProviderDriver` → `ProviderInstance`)** in `packages/provider-core/src/server/driver.ts`: owns settings decoding, status/model/auth/maintenance probes, workspace discovery (`snapshotForCwd`, `workspaceRescans`, `runtimeModeLimitsForCwd`), optional text generation, optional auth flows, optional usage readers, and creation of the orchestration adapter.
2. **Execution Runtime (`ProviderAdapterV2` → `ProviderAdapterV2SessionRuntime`)** in `packages/provider-core/src/server/ProviderAdapter.ts`: exposes a 12-category `OrchestrationV2ProviderCapabilities` matrix, selection transition planning, session opening, thread/turn/steer/interrupt/rollback/fork/compact/request-response operations, and an 18-variant `ProviderAdapterV2Event` stream.
3. **Client Metadata (`ProviderClientDefinition`)** in `packages/provider-core/src/client.ts`: registers the driver slug, display label, SVG icon, model-family short-name prefixes, browser-safe Effect `Schema` for settings forms, and environment variable field metadata.

### Direct Implications for Downstream Decision Tickets

- **For `#130` (Wire protocol, transport, and Resident Daemon attachment model)**:
  - `t3code` natively supports **multi-thread session pooling** via `sessions.supportsMultipleProviderThreadsPerSession: true` (used by `CodexDriver` and `OpenCode` v2; `Orchestrator.ts#L1929-L1934` derives one shared `providerSessionId` per `providerInstanceId`).
  - However, `ProviderSessionManager` tracks per-thread MCP credentials and idle unloads on that pooled session, and `backgroundTasksEndWithProcess: true` instructs T3 Code to clear pending **Background Jobs** when the T3-side session handle closes (`ProviderAdapter.ts#L800-L805`). If Pike attaches to an out-of-process **Resident Daemon**, `packages/provider-pike` must **not** set `backgroundTasksEndWithProcess: true` (or must distinguish ephemeral subprocesses from persistent **Resident Sessions**) and can leverage `canResumeAfterRestart: true` + `unloadThread` + `idleTimeoutMs`.
- **For `#131` (Tool execution interception, `RuntimeMode`, and approval handshake)**:
  - Flagship parity requires `runtimePolicy.enforcement: "native"` (like `CodexDriver` and `ClaudeDriver`) rather than `PiDriver`'s `"client-boundary"` injected JS extension hook (`packages/provider-pi/src/server/mcpExtensionSource.ts#L466-L485`).
  - T3 Code's `RuntimeMode` has four ranked tiers (`approval-required` < `auto-accept-edits` < `auto` < `full-access`), plus an administrator ceiling `maxRuntimeMode` and per-folder exclusions `runtimeModeLimitsForCwd`. Omitting `supportedRuntimeModes` on `ServerProvider` advertises all 4 modes; omitting `auto` (as `PiDriver` and non-auto `AntigravityDriver` do) cleanly hides `auto` in the composer and downgrades unsupported requests to `approval-required` (`RuntimePolicy.ts#L82-L91`).
  - Live tool approvals flow through `OrchestrationV2RuntimeRequest` (`kind: "command" | "file-read" | "file-change" | "mcp-elicitation" | "permission"`) + matching `approval_request` turn item + `respondToRuntimeRequest({ requestId, decision, feedback })`. Supporting `feedback` on decline (`responseCapability.supportsFeedback: true`, as `ClaudeDriver` does) is a high-value flagship UX capability.
- **For `#133` (Plan Mode and structured user questions in Headless Core)**:
  - Showing the Plan/Default composer toggle requires `ServerProvider.showInteractionModeToggle: true` (only `CodexDriver` and `ClaudeDriver` set this today; `AntigravityDriver` and `PiDriver` set `false`).
  - Plan Mode is modeled by `runtimePolicy.interactionMode: "plan"` combined with two distinct `OrchestrationV2PlanArtifact` kinds emitted via `plan.updated` + matching `TurnItem`:
    - `proposed_plan` (markdown proposal, streamed or captured on `ExitPlanMode` while holding execution until user feedback/implementation in a later turn).
    - `todo_list` (structured step checklist with `id`, `text`, `status: "pending" | "running" | "completed"`).
  - Structured questions use `OrchestrationV2RuntimeRequest` (`kind: "user_input"`) + `user_input_request` turn item with `OrchestrationV2UserInputQuestion[]` (`id`, `header`, `question`, `options[]` with optional `preview`/`value`, `multiSelect`, `minSelections`, `allowCustomAnswer`, `initialAnswer`, `required`) and accept `answers` (plus attachments encoded into text/answer payload).

---

## 2. T3 Code First-Class Provider Contract

### 2.1 Server-Side `ProviderDriver` & `ProviderInstance`

Defined in `packages/provider-core/src/server/driver.ts`:

- **`ProviderDriver<Config, R, UsageR>`** (`driver.ts#L132-L143`):
  - `driverKind: ProviderDriverKind` — branded slug matching `/^[a-zA-Z][a-zA-Z0-9_-]*$/` (max 64 chars, `packages/contracts/src/providerInstance.ts#L7-L18`). Unlike `UsageProviderKind`, `ProviderDriverKind` is an **open** branded string, not a closed literal union.
  - `metadata: ProviderDriverMetadata` (`driver.ts#L27-L34`): `displayName`, optional `snapshotOmitsDisplayName`, `supportsMultipleInstances` (defaults `true`), `hasDefaultInstance`.
  - `configSchema: Schema.Codec<Config, unknown>` and `defaultConfig: () => Config`.
  - `create(input: ProviderDriverCreateInput<Config>): Effect<ProviderInstance, ProviderDriverError, R | Scope>` (`driver.ts#L117-L141`): receives `instanceId`, `displayName`, `accentColor`, `environment: ResolvedProviderInstanceEnvironment` (secret references already resolved to plain values), `enabled`, optional `usageAccess: Effect<boolean>` (read live on each probe), and decoded `config`. Must share no mutable state across instances and fail with `ProviderDriverError` (never throw defects).
  - Optional `usage?: ProviderUsageReader<Config, UsageR>` (`driver.ts#L142`, `packages/provider-core/src/server/usage.ts#L124-L155`): either `kind: "transcripts"` (JSONL/line parser with incremental state cache and directory discovery) or `kind: "scan"` (custom scan reader).

- **`ProviderInstance`** (`driver.ts#L44-L100`):
  - **Required identity & core services**:
    - `instanceId`, `driverKind`, `continuationIdentity: { driverKind, continuationKey }` (threads can natively continue across instances sharing a `continuationKey`, `driver.ts#L102-L115`), `displayName`, `accentColor`, `enabled`.
    - `snapshot: ManagedServerProvider` (`packages/provider-core/src/server/snapshot.ts`, typically built with `makeManagedServerProvider` from `managedProvider.ts`).
    - `orchestrationAdapter: ProviderAdapterV2["Service"]`.
    - `textGeneration: ProviderTextGeneration` (`packages/provider-core/src/server/textGeneration.ts#L124-L148`: 6 methods — commit message, PR content, branch name, thread title, review guide, transcription post-processing).
  - **Optional first-class extensions**:
    - `snapshotForCwd?: (cwd: string) => Effect<ProviderWorkspaceSnapshot, ProviderDriverError>` (`driver.ts#L36-L42, L52-L54`): returns machine `ServerProvider` augmented with workspace-scoped `slashCommands`, `slashCommandsPending`, `skills`, optional `optionDescriptors`, `workspaceModels`, and `workspaceModelsPending`. Cached by `ProviderRegistry` with a 5-minute TTL (`PROVIDER_WORKSPACE_SNAPSHOT_TTL_MS = 5 * 60_000`, `packages/contracts/src/server.ts#L162-L176`).
    - `runtimeModeLimitsForCwd?: (cwd: string) => Effect<ReadonlyArray<ProviderRuntimeModeLimit>>` (`driver.ts#L59-L61`): fast, config-only check (never spawns the provider) returning modes disabled in `cwd` with `reason: "managed-settings" | "user-settings" | "project-settings" | "settings"` (`packages/contracts/src/server.ts#L179-L195`).
    - `workspaceRescans?: Stream<string>` (`driver.ts#L66`): emits `cwd`s whose skills/commands/models changed (e.g., after session init); registry rescans only already-requested `cwd`s and stamps `workspaceRescannedAt`.
    - `refreshModels?: () => Effect<void, ProviderDriverError>` (`driver.ts#L67`): explicit on-demand catalog refresh.
    - `invalidateCaches?: Effect<void>` (`driver.ts#L68`).
    - `afterUpdate?: Effect<void, ProviderDriverError>` (`driver.ts#L70`): moves a long-lived service onto an updated binary before re-reading its version.
    - `consumeResetCredit?: (creditId?: string) => Effect<ProviderConsumeResetCreditOutcome, ProviderDriverError>` (`driver.ts#L71-L73`).
    - `auth?: ProviderAuthController` (`driver.ts#L76`, `packages/provider-core/src/server/auth.ts#L12-L58`): interactive sign-in/logout/OAuth callback state machine.
    - `acpSessionManagement` (`driver.ts#L77-L99`): ACP registry session/sub-provider CRUD.

- **Host Environment Injection (`ProviderHost`)** (`packages/provider-core/src/server/ProviderHost.ts#L16-L65`):
  - Standalone packages receive `paths` (`cwd`, `baseDir`, `stateDir`, `providerStatusCacheDir`, `attachmentsDir`), `settings` (`get`, `withSnapshot`, `changes`, `subscribe`), `shouldRunBackgroundWork`, `awaitServerReady`, `resolveAttachmentPath`, `resolveExtractedTextPath`, `trackAgent` (registers live child processes with `T3CODE_THREAD_ID` for local server discovery), `credentials(namespace, bindingId)`, and `compatibility` (version policy lookup backed by `model-manifest.json`).

### 2.2 `ProviderAdapterV2` & `ProviderAdapterV2SessionRuntime`

Defined in `packages/provider-core/src/server/ProviderAdapter.ts`:

- **`ProviderAdapterV2` Service** (`ProviderAdapter.ts#L911-L945`):
  - `instanceId`, `driver`, optional `checksVersionAtHandshake?: boolean`, optional `retired?: Effect<void>` (stamped by `ProviderInstanceRegistry.ts#L424` on settings change/disable/removal).
  - `getCapabilities(): Effect<OrchestrationV2ProviderCapabilities, ProviderAdapterV2Error>`.
  - `planSelectionTransition(input): Effect<ProviderSelectionTransitionPlan, ProviderAdapterV2Error>` (`selectionTransition.ts#L9-L13`): returns `apply_on_next_turn`, `restart_session`, `create_with_handoff`, or `reject`.
  - Optional `needsOwnTurn?({ text, providerThreadId }): Effect<boolean>` (`ProviderAdapter.ts#L937-L940`): pure, I/O-free check deciding if a steer text must wait for its own turn (e.g., slash commands).
  - `openSession(input: ProviderAdapterV2OpenSessionInput): Effect<ProviderAdapterV2SessionRuntime, ProviderAdapterV2Error, Scope>` (`ProviderAdapter.ts#L569-L579, L941-L943`): receives `threadId`, `providerSessionId`, `modelSelection`, `runtimePolicy`, optional `promptSuggestions: Effect<boolean>`, `resumeFromSession`, `initialNativeThreadId`, `initialProviderItemIdentityVersion`.

- **`ProviderAdapterV2SessionRuntime`** (`ProviderAdapter.ts#L782-L909`):
  - **Required properties & methods**:
    - `instanceId`, `driver`, `providerSessionId`, `providerSession: OrchestrationV2ProviderSession`, `events: Stream<ProviderAdapterV2Event, ProviderAdapterV2Error>`.
    - `ensureThread`, `resumeThread`, `startTurn`, `steerTurn`, `interruptTurn`, `respondToRuntimeRequest`, `readThreadSnapshot`, `rollbackThread`, `forkThread`.
  - **Optional properties & methods**:
    - Lifecycle/pooling: `canResumeAfterRestart`, `idleTimeoutMs`, `subscribeEvents`, `backgroundTasksEndWithProcess`, `unloadThread({ providerThread, awaitClosed?, archive? })`.
    - Background work: `hasPendingBackgroundWork`, `hasPendingBackgroundWorkForThread(providerThread, { includeSubagents? })`, `stopTask`, `awaitBackgroundTasks`, `stopSubagent`.
    - Context/Model/History: `getModelContextWindow`, `canReuseContextUsage`, `nativeTurnKept`, `normalizeThreadLoadModelSelection`, `injectHistory`, `resumeTurn`, `compactThread`, `applyModelSelection`, `applyThreadTitle`.
    - Integrations: `mcpApps` (`listTools`, `callTool`, `readResource`), `mcpSignIn` (`start`, `complete`, `reconnect?`), `uploadFeedback`.

- **All 18 `ProviderAdapterV2Event` Types** (`ProviderAdapter.ts#L101-L253`):
  1. `app_thread.created`
  2. `provider_session.updated` (carries `status`, `capabilities`, `extensionStatuses`, `startupPhase`, `lastError`)
  3. `provider_thread.updated` (carries `nativeThreadRef`, `nativeConversationHeadRef`, `pendingBackgroundTasks`, `contextUsage`, `nativeMetadata`, `goal`, plus `pendingBackgroundWork`, `sessionScoped`, `retainedNativeTurnIds`)
  4. `thread_model_selection.updated` (agent-initiated option change with optimistic `from -> to` guard)
  5. `provider_turn.updated` (carries `tokenUsage`, `turnTokenUsage`, `model`, `promptDropped`, `retainedRuntimeRequestIds`)
  6. `node.updated` (execution tree nodes)
  7. `subagent.updated`
  8. `message.updated` (conversation messages)
  9. `turn_item.updated` (21 `OrchestrationV2TurnItem` variants — `packages/contracts/src/orchestrationV2.ts#L2064-L2309`: `notification`, `user_message`, `assistant_message` (with `phase: "commentary" | "partial_answer" | "final_answer"` & `delivery: "async"`), `reasoning`, `proposed_plan`, `todo_list`, `user_input_request`, `file_change`, `command_execution` (with `monitor`, `completionWake: "always"`), `file_search`, `web_search`, `approval_request`, `checkpoint`, `run_interrupt_request`, `run_interrupt_result`, `system_notice` (with `mcpSignIn`), `error`, `compaction`, `handoff`, `fork`, `thread_created`, `secret_request`, `link_request`, `feedback_request`, `handoff_request`, `subagent`, `dynamic_tool`)
  10. `steer.updated` (`status: "pending" | "completed" | "cancelled"`, optional `atPromptStart: true`)
  11. `background_work.updated` (`providerTurnId`, `pending: boolean`)
  12. `background_work.lost` (when a live process exits before background tasks report back)
  13. `command_output.delta` (ephemeral streaming chunk for a `TurnItemId`)
  14. `prompt_suggestion.updated` (predicted next prompt after root terminal)
  15. `runtime_request.updated` (pending/resolved/expired/cancelled approval or user-input request)
  16. `plan.updated` (`proposed_plan` or `todo_list` `OrchestrationV2PlanArtifact`)
  17. `turn.terminal` (non-failed: `"completed" | "interrupted" | "cancelled"`, `threadDisposition: "reusable" | "broken"`, optional `promptDropped: true`, `retainedRuntimeRequestIds`)
  18. `turn.terminal` (failed: `status: "failed"`, `failure: OrchestrationV2ProviderFailure` with `class: "usage_limit" | "provider_error" | "transport_error" | "permission_error" | "validation_error" | "unknown"`, optional `retry`, `childTurnsContinue: true`)

### 2.3 Policy, Runtime, Usage, Attachment, and Option Schemas

- **Runtime & Interaction Policy** (`packages/contracts/src/providerPolicy.ts`, `ProviderAdapter.ts#L52-L78`):
  - `RuntimeMode`: `"approval-required"` (rank 0) < `"auto-accept-edits"` (rank 1) < `"auto"` (rank 2) < `"full-access"` (rank 3, default `DEFAULT_RUNTIME_MODE`, `providerPolicy.ts#L25-L43`).
  - `ProviderInteractionMode`: `"default" | "plan"` (`providerPolicy.ts#L45-L47`).
  - `ProviderAdapterV2RuntimePolicy`: `{ runtimeMode, interactionMode, cwd, approvalPolicy?, sandboxPolicy?, maxRuntimeMode?, workspace?: { folders, extraRoots } }` (`ProviderAdapter.ts#L52-L78`). Note `workspace.extraRoots` instructs adapters to grant extra writable roots in multi-folder threads.
  - `ProviderRequestKind`: `"command" | "file-read" | "file-change" | "mcp-elicitation" | "permission"` (`providerPolicy.ts#L49-L56`).
  - `ProviderApprovalDecision`: `"accept" | "acceptForSession" | "acceptAlways" | "decline" | "cancel"` (`providerPolicy.ts#L58-L65`).
  - `ProviderApprovalOption`: `{ decision, label, warning? }` (`providerPolicy.ts#L72-L77`).
  - `ProviderApprovalFullAccessOverride`: `"ask_rule" | "provider_check"` (`providerPolicy.ts#L69-L70`) — explains why an approval surfaced even under `full-access`.
  - `OrchestrationV2RuntimeRequest`: adds `"dynamic_tool_call" | "user_input" | "auth_refresh"` to `ProviderRequestKind`, and specifies `responseCapability`: `live` (with optional `supportsFeedback: boolean`), `message`, or `not_resumable` (`orchestrationV2.ts#L1499-L1524`).

- **Token & Context Accounting** (`packages/contracts/src/providerRuntime.ts#L30-L86`, `orchestrationV2.ts#L304-L317`):
  - `ThreadTokenUsageSnapshot` (on `provider_thread.updated` → `contextUsage`): `usedTokens`, `totalProcessedTokens?`, `maxTokens?`, `inputTokens?`, `cachedInputTokens?`, `outputTokens?`, `reasoningOutputTokens?`, `last*` per-call variants, `toolUses?`, `durationMs?`, `compactsAutomatically?`, `autoCompactThreshold?`, `cost?: { amount, currency }`.
  - `OrchestrationV2ProviderTurnTokenUsage` (on `provider_turn.updated` → `tokenUsage`, drives context meter & cache countdown): `usedTokens`, `maxTokens?`, `inputTokens?`, `cachedInputTokens?`, `outputTokens?`, `reasoningOutputTokens?`, `promptCacheTtlMs?`, `autoCompactThreshold?`, `promptCacheExpiresAt?`, `updatedAt`.
  - `TurnTokenUsage` (on `provider_turn.updated` → `turnTokenUsage`, drives per-turn billing/telemetry): `usageScope: "main_agent"`, `usageStatus: "complete" | "partial" | "unavailable"`, `inputTokens` (includes cache reads & writes), `outputTokens` (includes `reasoningTokens` subset), `cachedInputTokens?`, `cacheCreationTokens?`, `reasoningTokens?`, `hasSubagents`, `models?`, `localCommand?`, `otherUsage?: { inputTokens, outputTokens }`.

- **Attachments** (`packages/contracts/src/chatAttachment.ts`, `packages/provider-core/src/server/attachmentPrompt.ts`):
  - Limits (`chatAttachment.ts#L13-L23`): max 120,000 input chars, max 100 attachments, 10 MiB per image (80 MiB total images), 50 MiB per file; supported native image MIME types: `image/gif`, `image/jpeg`, `image/png`, `image/webp`.
  - `ChatImageAttachment` carries optional `source: SnapShotSource` (`appName`, `windowTitle`, `accessibleText?`, or `accessibility`: `flat-text` / `element-tree` with pixel bounds).
  - `ChatFileAttachment` carries optional `source: { _tag: "pasted-text" }` (explicitly kept path-only so agents read selectively).
  - Shared helper `providerMessageTextWithAttachmentPaths` (`attachmentPrompt.ts#L160-L238`) injects `[Attached <type> "<name>" is saved at: <path> (text extracted to: <extracted>)]` lines and compacts `SnapShotSource` accessibility JSON within `PROVIDER_SEND_TURN_MAX_INPUT_CHARS`, wrapped in prompt-injection guard markers.

- **Model Capabilities & `ProviderOptionDescriptor`** (`packages/contracts/src/model.ts#L7-L117`, `packages/client-runtime/src/modelTraits.ts`):
  - Two descriptor types: `select` (`id`, `label`, `description?`, `options: { id, label, description?, isDefault? }[]`, `currentValue?`, `promptInjectedValues?`, `role?: "reasoning" | "mode"`) and `boolean` (`id`, `label`, `description?`, `currentValue?`, `role?: "mode"`).
  - `modelTraits.ts#L12-L29` treats any `select` with `role === "reasoning"` or `id` in `["effort", "reasoningEffort", "variant", "thinking"]` as the primary reasoning control rendered with `EffortGlyph` in `TraitsPicker.tsx`. Special display shortcuts exist for `fastMode` (boolean), `ultracode` (boolean), and `serviceTier` (select with `"Fast"`/`"Ultrafast"` labels); all other `select`/`boolean` descriptors render generically in `TraitsPicker`!

- **Client Registration (`ProviderClientDefinition`)** (`packages/provider-core/src/client.ts#L35-L55`):
  - `driverKind`, `label`, `icon?: ProviderIcon` (light/dark fill + SVG paths + optional linear gradients), `modelFamilies?: string[]` (stripped for short model names), `settingsSchema` (built via `makeProviderSettingsSchema`, browser-safe), `environmentFields?: ProviderEnvironmentField[]`, `hasDefaultInstance?`, `badgeLabel?`, `featured?: boolean` (`false` places under "Show more"), `acpRegistryAgentIds?: string[]` (deduplicates against ACP Registry list).

---

## 3. Flagship Drivers vs. `PiDriver` Parity Matrix

### 3.1 Architecture, Snapshot & Presentation

| Dimension | `CodexDriver` | `ClaudeDriver` | `AntigravityDriver` | `PiDriver` |
|---|---|---|---|---|
| **Package / Location** | Built-in (`apps/server/src/provider/Drivers/CodexDriver.ts`, `CodexProvider.ts`, `Adapters/CodexAdapterV2.ts`) | Built-in (`apps/server/src/provider/Drivers/ClaudeDriver.ts`, `ClaudeProvider.ts`, `Adapters/ClaudeAdapterV2.ts`) | Built-in + `@t3tools/provider-acp` (`Drivers/AntigravityDriver.ts`, `AntigravityProvider.ts`, `Adapters/AntigravityAdapterV2.ts`) | Standalone (`packages/provider-pi/`) |
| **Wire Transport** | Long-lived `codex app-server` JSON-RPC (`effect-codex-app-server`) | `@anthropic-ai/claude-agent-sdk` `query()` over subprocess stdio | ACP JSON-RPC (`agy acp`, `effect-acp`) | `pi --mode rpc` JSONL over stdio (`packages/provider-pi/src/server/rpc.ts`) |
| **Multi-instance / Continuation** | `supportsMultipleInstances: true`; continuation keyed by `CODEX_HOME` layout (`CodexDriver.ts#L172, L213`) | `supportsMultipleInstances: true`; continuation keyed by Claude home (`ClaudeDriver.ts#L103, L156`) | `supportsMultipleInstances: true`; continuation keyed by profile dir | `supportsMultipleInstances: true`; default per-instance continuation (`driver.ts#L81, L103`) |
| **`showInteractionModeToggle`** | `true` (`CodexProvider.ts#L153`) | `true` (`ClaudeProvider.ts#L98`) | `false` (`AntigravityProvider.ts#L273`) | `false` (`status.ts#L61`) |
| **`reportsContextWindow`** | `true` (`CodexProvider.ts#L154`) | `true` (`ClaudeProvider.ts#L99`) | Omitted / `false` (reports `contextUsage` via ACP) | `true` (`status.ts#L63`) |
| **`supportedRuntimeModes`** | Omitted → **all 4** (`approval-required`, `auto-accept-edits`, `auto`, `full-access`) (`RuntimePolicy.ts#L86`) | Omitted → **all 4**, with per-cwd `runtimeModeLimitsForCwd` disabling `auto` if blocked (`ClaudeDriver.ts#L548-L564`) | Dynamic: 3 modes (`no auto`) or all 4 if session advertises `auto`, persisted across probes (`AntigravityProvider.ts#L239-L254`) | Fixed 3 modes: `["approval-required", "auto-accept-edits", "full-access"]` (`status.ts#L62`) |
| **`supportsConversationRollback`** | Omitted (via `capabilities.checkpointing.providerCanRollbackConversation: true`) | Omitted (via `providerCanRollbackConversation: true`) | `true` (`AntigravityProvider.ts#L291`; ACP replays kept history on fresh session) | Omitted (via `providerCanRollbackConversation: true`, uses native tree/branch rollback) |
| **`supportsTextGeneration`** | Default (`true`) (`CodexTextGeneration.ts`) | Default (`true`) (`ClaudeTextGeneration.ts`) | Dynamic (`isAntigravityTextGenerationAvailable`, `AntigravityDriver.ts#L1125`) | Dynamic per-model (`--no-extensions` probe marks extension-only models `false`, `status.ts#L206-L289, L658`) |
| **Auth Controller (`auth`)** | Yes (`makeCodexCliAuth` + watches `auth.json`, `CodexDriver.ts#L357, L457-L501`) | Yes (`makeClaudeAuth`, `ClaudeDriver.ts#L456`) | Yes (`AntigravityAuth` OAuth/API key/platform, `AntigravityDriver.ts#L1278`) | No (`auth` omitted; terminal `/login` or env API key, `status.ts#L632`) |
| **Usage Reader / Limits** | Both: `codexUsageReader` + `probeCodexUsageLimits` + `consumeResetCredit` (`CodexDriver.ts#L176, L312, L406`) | Both: `claudeUsageReader` + `checkUsageLimits` + `consumeResetCredit` (`ClaudeDriver.ts#L107, L346, L470`) | Both: `antigravityUsageReader` + `usage.probe` (`AntigravityDriver.ts#L1110`) | `piUsageReader` only (JSONL transcript scan, `driver.ts#L83`); no `usageLimits` |
| **Maintenance / Auto-Update** | npm + mise + native `codex update` (`CodexDriver.ts#L100-L117`) | Custom `makeClaudeMaintenanceResolution` (`ClaudeDriver.ts#L146`) | Managed `AntigravityInstallation` | npm + mise + native `pi update --self` (`driver.ts#L45-L50`) |

### 3.2 `OrchestrationV2ProviderCapabilities` Exact Flag Matrix

Primary sources: `CodexAdapterV2.ts#L368-L463`, `ClaudeAdapterV2.ts#L705-L803`, `AntigravityAdapterV2.ts#L74-L90` (overlaying `packages/provider-acp/src/server/adapter.ts#L997-L1091, L1143-L1182`), and `packages/provider-pi/src/server/adapter.ts#L108-L201`.

| Group | Capability Flag | `Codex` | `Claude` | `Antigravity` (base → negotiated) | `Pi` |
|---|---|---:|---:|---:|---:|
| **runtimePolicy** | `enforcement` | `"native"` | `"native"` | `"client-boundary"` | `"client-boundary"` |
| **sessions** | `supportsMultipleProviderThreadsPerSession` | `true` | `false` | `false` | `false` |
| | `supportsModelSwitchInSession` | `true` | `true` | `true` (negotiated) | `true` |
| | `supportsProviderSwitchingViaHandoff` | `true` | `true` | `true` | `true` |
| | `supportsRuntimeModeSwitchInSession` | `true` | `false` | `true` | `false` |
| | `pendingRequestsSurviveRestart` | `false` | `false` | `false` | `false` |
| **threads** | `canCreateEmptyThread` | `true` | `true` | `true` | `true` |
| | `canReadThreadSnapshot` | `true` | `false` | `false` → `agent.loadSession` | `true` |
| | `canRollbackThread` | `true` | `true` | `true` | `true` |
| | `canForkThread` | `true` | `true` | `false` → `session.fork != null` | `true` |
| | `canForkFromTurn` | `true` | `true` | `false` → `canFork && forksFromTurn` | `true` |
| | `canForkWhileSourceRunning` | `true` | `true` | `undefined` (`false`) | `undefined` (`false`) |
| | `canForkFromSubagentThread` | `true` | `false` | `false` | `false` |
| | `exposesNativeThreadId` | `true` | `true` | `true` | `true` |
| **turns** | `supportsNativeGoals` | `undefined` | `undefined` | Dynamic (`/goal` advertised, `AntigravityDriver.ts#L1156`) | `undefined` |
| | `exposesNativeTurnId` | `true` | `false` | `false` | `false` |
| | `emitsTurnStarted` / `emitsTurnCompleted` | `true` / `true` | `true` / `true` | `true` / `true` | `true` / `true` |
| | `supportsInterrupt` | `true` | `true` | `true` | `true` |
| | `supportsNativeResume` | `true` | `true` | `false` | `false` |
| | `supportsActiveSteering` | `true` | `true` | `false` → `steersWithPrompt` (`true`) | `true` |
| | `activeSteeringInterruptsTools` | `undefined` | `false` | `undefined` | `undefined` |
| | `activeSteeringAcceptsAttachments` | `undefined` | `undefined` | `undefined` | `undefined` |
| | `activeSteeringDuringCompaction` | `true` | `true` | `undefined` | `undefined` |
| | `supportsSteeringByInterruptRestart` | `true` | `false` | `true` | `false` |
| | `supportsQueuedMessages` | `true` | `true` | `true` | `true` |
| | `terminalStatusQuality` | `"strong"` | `"strong"` | `"strong"` | `"strong"` |
| **streaming** | `streamsAssistantText` | `true` | `true` | `true` | `true` |
| | `streamsReasoning` | `true` | `true` | `true` | `true` |
| | `streamsToolOutput` | `true` | `false` | `true` | `true` |
| | `streamsPlanText` | `true` | `false` | `false` | `false` |
| | `emitsMessageCompleted` | `true` | `true` | `true` | `true` |
| **tools** | `exposesToolItemIds` | `true` | `true` | `true` | `true` |
| | `emitsToolStarted` / `Completed` / `Output` | `true` / `true` / `true` | `true` / `true` / `true` | `true` / `true` / `true` | `true` / `true` / `true` |
| | `supportsMcpTools` | `true` | `true` | `true` | `true` |
| | `supportsDynamicToolCallbacks` | `true` | `true` | `false` | `false` |
| | `supportsBackgroundWait` | `undefined` | `true` | `true` | `undefined` |
| **approvals** | `supportsCommandApproval` | `true` | `true` | `true` | `true` |
| | `supportsFileReadApproval` | `true` | `true` | `true` | `false` |
| | `supportsFileChangeApproval` | `true` | `true` | `true` | `true` |
| | `supportsApplyPatchApproval` | `true` | `false` | `false` | `false` |
| | `approvalsHaveNativeRequestIds` | `true` | `true` | `false` | `true` |
| | `approvalCallbacksAreLiveOnly` | `true` | `true` | `true` | `true` |
| | `approvalsCanOriginateFromSubagents` | `true` | `false` | `false` | `false` |
| **planning** | `emitsPlanUpdated` | `true` | `true` | `true` | `false` |
| | `emitsTodoList` | `true` | `true` | `true` | `false` |
| | `emitsProposedPlan` | `true` | `true` | `false` | `false` |
| | `supportsStructuredQuestions` | `true` | `true` | `true` | `true` |
| | `planDeltasHaveItemIds` | `true` | `false` | `false` | `false` |
| **subagents** | `supportsSubagents` | `true` | `true` | `true` | `true` |
| | `exposesSubagentThreadIds` | `true` | `false` | `false` | `false` |
| | `emitsSubagentLifecycle` | `true` | `true` | `false` | `true` |
| | `canWaitForSubagents` / `canCloseSubagents` | `true` / `true` | `false` / `false` | `false` / `false` | `false` / `false` |
| | `canForkSubagentThread` | `true` | `false` | `false` | `false` |
| **context** | `acceptsSystemContext` / `DeveloperContext` | `true` / `true` | `true` / `true` | `false` / `false` | `false` / `false` |
| | `acceptsSyntheticUserContext` | `true` | `true` | `true` | `true` |
| | `canGenerateSummaries` | `true` | `true` | `true` | `false` |
| | `canConsumeHandoffSummaries` / `Delta` / `Full` | `true` / `true` / `true` | `true` / `true` / `true` | `true` / `true` / `true` | `true` / `true` / `true` |
| **checkpointing** | `appCanCheckpointFilesystem` | `true` | `true` | `true` | `true` |
| | `supportsNestedCheckpointScopes` | `true` | `true` | `true` | `false` |
| | `providerCanRollbackConversation` | `true` | `true` | `false` (replay fallback) | `true` |
| | `providerRollbackReturnsSnapshot` | `true` | `true` | `true` | `true` |
| | `providerCanReadConversationSnapshot` | `true` | `false` | `false` → `canLoad` | `true` |
| **identity** | `nativeThreadIds` / `TurnIds` / `ItemIds` / `RequestIds` | `strong` / `strong` / `strong` / `strong` | `strong` / `weak` / `strong` / `strong` | `strong` / `weak` / `weak` / `weak` | `strong` / `weak` / `strong` / `strong` |

### 3.3 Behavioral Deep-Dive Parity Matrix

| Feature Area | `CodexDriver` | `ClaudeDriver` | `AntigravityDriver` | `PiDriver` |
|---|---|---|---|---|
| **`RuntimeMode` mapping** | Native per-turn params (`CodexAdapterV2.ts#L872-L920`):<br>• `approval-required`: `untrusted` + `readOnly` sandbox<br>• `auto-accept-edits`: `on-request` + `workspaceWrite` (+ `extraRoots`)<br>• `auto`: `on-request` + `approvalsReviewer: "auto_review"` + `workspaceWrite`<br>• `full-access`: granular `{ mcp_elicitations: true, others: false }` + `dangerFullAccess` | Native SDK `permissionMode` (`ClaudeAdapterV2.ts#L3993-L4108`):<br>• `plan` interactionMode overrides to `"plan"`<br>• `approval-required` → `"default"`<br>• `auto-accept-edits` → `"acceptEdits"`<br>• `auto` → `"auto"` (subject to `runtimeModeLimitsForCwd`)<br>• `full-access` → `"bypassPermissions"` (+ `allowDangerouslySkipPermissions: true`, downgraded if disabled) | ACP session mode + client disposition (`AntigravityAcpSupport.ts#L159-L260`):<br>• `agy` rejects `yolo`/`auto_edit`, so stays in `default` and T3 answers `requestPermission` from live policy (`full-access` auto-allow, `auto-accept-edits` auto-allow edits + T3 MCP)<br>• `auto` uses native ACP `auto` mode when advertised; T3 asks user for escalated requests | Injected Pi extension (`mcpExtensionSource.ts#L466-L485`):<br>• `full-access`: no-op<br>• Always allows built-in read-only tools, `tool_search`, and read-only T3 MCP tools<br>• `auto-accept-edits`: allows built-in file edits inside `ctx.cwd`<br>• Otherwise calls `ctx.ui.confirm()` and returns `{ block: true }` on decline. Session restarts on mode change (`supportsRuntimeModeSwitchInSession: false`). |
| **Approvals & Elicitations** | Server RPC handlers (`CodexAdapterV2.ts#L6632-L7155`):<br>• `item/commandExecution/requestApproval` → `command`<br>• `item/fileChange/requestApproval` → `file-change`<br>• `item/permissions/requestApproval` → `file-read` / `permission`<br>• `mcpServer/elicitation/request` → `mcp-elicitation`<br>• `item/tool/requestUserInput` → `user_input_request` | SDK callbacks (`ClaudeAdapterV2.ts#L14115-L14415`):<br>• `canUseTool("AskUserQuestion")` → `user_input_request`<br>• `canUseTool("ExitPlanMode")` → captures `proposed_plan`, denies to hold turn<br>• `canUseTool(*)` → `approval_request` (`command`/`file-read`/`file-change`) with `supportsFeedback` & `fullAccessOverride` safety checks<br>• `onElicitation` → `mcp-elicitation` (with `pushHooks` support for T3's own MCP server) | ACP `requestPermission` + elicitation (`AntigravityProtocol.ts#L114-L272`):<br>• Approval options mapped from `allow_once`/`allow_always`/`reject_once` (+ security warnings)<br>• Single-choice user-input prompts extracted from permission requests<br>• Multi-question `ask_question` MCP form elicitations parsed via `extractAntigravityElicitationForm` (folds `qN_other` into `allowCustomAnswer`) | `extension_ui_request` (`packages/provider-pi/src/server/adapter.ts#L1900-L2010`):<br>• `method === "confirm"` → `approval_request` (`command` or `file-change` inferred from title)<br>• `method === "select" \| "input" \| "editor"` → `user_input_request` (with single-select custom answer routing) |
| **Plan Mode & Artifacts** | Native `interactionMode: "plan"` sent on turn start (`CodexAdapterV2.ts#L1055`). Streams `proposed_plan` deltas (`streamsPlanText: true`, `planDeltasHaveItemIds: true`, `#L5164-L5248`) and emits `todo_list` (`#L5250-L5323`). | Native `permissionMode: "plan"` (`ClaudeAdapterV2.ts#L3996`). Captures `proposed_plan` via `ExitPlanMode` interception (`#L14184-L14202`), emits `todo_list` from `TodoWrite`/`Task*` (`#L13335, L13465`). | No Plan Mode toggle (`showInteractionModeToggle: false`). Rewrites `update_steps` tool calls into ACP `plan` notifications → `todo_list` (`AntigravityProtocol.ts#L654-L677`). | Explicitly rejects `interactionMode === "plan"` with protocol error (`adapter.ts#L501-L502, L3504-L3505`). No `proposed_plan` or `todo_list`. |
| **`snapshotForCwd`, Slash Commands & Skills** | Machine probe exposes static `CODEX_SLASH_COMMANDS` (`/compact`, `/goal`, `/feedback`, `CodexProvider.ts#L1081-L1093`); `snapshotForCwd` runs `makeCodexSkillsProbe` over app-server (`CodexDriver.ts#L379-L402`). | Machine probe gets CLI commands + `/compact`; `snapshotForCwd` scans workspace skills (including `userInvocationOnly` / `userInvocable`) + probes workspace commands with `slashCommandsPending` fallback (`ClaudeProvider.ts#L635-L666`). Emits `workspaceRescans` on session init (`ClaudeDriver.ts#L196, L210, L546`). | `snapshotForCwd` scans `discoverAntigravitySkills` from filesystem and merges live ACP `AvailableCommandsUpdated` (`AntigravityDriver.ts#L1170, L1259-L1275`; `AntigravityProvider.ts#L572, L612-L712`). | Machine probe spawns ephemeral `pi --mode rpc` for `get_state` + `get_available_models` + `get_commands` (prepends synthetic `/compact`, `commands.ts#L5-L30`, `status.ts#L188-L202`). `snapshotForCwd` spawns `pi --mode rpc` in `cwd` for `get_commands` (`driver.ts#L204-L227`, `status.ts#L303-L333`). |
| **Attachments** | `providerMessageTextWithAttachmentPaths` + native image items (`isProviderNativeImageAttachment`, `CodexAdapterV2.ts#L4342-L4360`). | `providerMessageTextWithAttachmentPaths` + native Anthropic image/PDF content blocks with tracked `claudeAttachmentBudget` (`ClaudeAdapterV2.ts#L3751-L3848`). | Custom `buildAntigravityPrompt` with native ACP image/resource blocks (10 MiB/image, 50 MiB total) + SnapShot context (`AntigravityAcpSupport.ts#L431-L565`). | `providerMessageTextWithAttachmentPaths` + reads image bytes as base64 into Pi RPC `images[]` (`adapter.ts#L3410-L3434`). |
| **Token, Context & Cache Reporting** | Emits `contextUsage`, `tokenUsage`, and per-turn `turnTokenUsage` (`CodexAdapterV2.ts#L7699`). Implements `canReuseContextUsage` (`#L8844`). | Fullest accounting: `contextUsage`, `tokenUsage` with **`promptCacheTtlMs`**, **`promptCacheExpiresAt`**, **`autoCompactThreshold`** (`ClaudeAdapterV2.ts#L307, L348-L363`), plus per-turn `turnTokenUsage` via `ClaudeTurnTokenUsage.ts` (tracks `cachedInputTokens`, `cacheCreationTokens`, `reasoningTokens`, `otherUsage`, `models`, `localCommand`) and `getModelContextWindow` (`#L16285`). | Emits `contextUsage` + `turnTokenUsage` via `acpPerTurnPromptUsage` (`reportsPerTurnPromptUsage: true`, `geminiPromptUsage: true`, `AntigravityAdapterV2.ts#L365-L366`; `provider-acp/adapter.ts#L10380`). | Emits live streaming `tokenUsage` on `provider_turn.updated` + final `get_session_stats` (`adapter.ts#L1048-L1112`) and `getModelContextWindow` (`#L3458`). **Does NOT emit `turnTokenUsage`** (no per-turn billing breakdown in `provider_turn.updated`). |
| **Model Options & Selection Transitions** | `reasoningEffort` (select), `serviceTier` (select), `cyberAccessProgram` (select) (`CodexProvider.ts#L171-L192`). `applyModelSelection` live (`CodexAdapterV2.ts#L9246`), `normalizeThreadLoadModelSelection` (`#L8845`). | `effort` (select, with `promptInjectedValues: ["ultrathink"]`), `fastMode` (boolean), `contextWindow` (`200k`/`1m`), `ultracode` (`model-manifest.json#L178-L795`). `applyModelSelection` live (`ClaudeAdapterV2.ts#L16547`). | Dynamic ACP `configOptions` (e.g., `thought_level` with `role: "reasoning"`, `AntigravityAcpSupport.ts#L271-L275`). Emits `thread_model_selection.updated` (`provider-acp/adapter.ts#L10514`). | Dynamic `thinking` (`off`..`max` clamped per model) + optional extension `serviceTier` (`modelCapabilities.ts#L35-L94`). `planSelectionTransition` returns `apply_on_next_turn` (`adapter.ts#L495-L497`); no live `applyModelSelection`. |
| **Optional Runtime Methods & Events** | `compactThread`, `injectHistory`, `resumeTurn`, `applyThreadTitle`, `applyModelSelection`, `unloadThread`, `uploadFeedback`, `mcpApps`, `mcpSignIn`, `backgroundTasksEndWithProcess`; emits `steer.updated`, `command_output.delta`, `background_work.updated`, `prompt_suggestion.updated`. | `needsOwnTurn`, `getModelContextWindow`, `resumeTurn`, `compactThread`, `mcpApps`, `mcpSignIn`, `applyModelSelection`, `applyThreadTitle`, `stopTask`, `awaitBackgroundTasks`, `stopSubagent`, `backgroundTasksEndWithProcess`; emits `steer.updated`, `command_output.delta`, `prompt_suggestion.updated`. | `checksVersionAtHandshake`, `canResumeAfterRestart`, `compactThread`, `awaitBackgroundTasks`, `applyModelSelection`; emits `steer.updated`, `subagent.updated`, `thread_model_selection.updated`; post-settle continuation for background work. | `canResumeAfterRestart: true`, `idleTimeoutMs`, `backgroundTasksEndWithProcess: true`, `getModelContextWindow`, `compactThread`; emits `steer.updated`, `command_output.delta`, `background_work.updated`, `subagent.updated`. No `mcpApps`/`mcpSignIn`/`resumeTurn`/`injectHistory`/`applyThreadTitle`/`prompt_suggestion.updated`. |

---

## 4. Minimal Wiring Points in `t3code` for Standalone `packages/provider-pike`

Audited by tracing every reference to `@t3tools/provider-pi` and `@t3tools/provider-kiro` across `t3code`.

### 4.1 Required Core Wiring (Minimum for a Working First-Class Standalone Package)

Create `packages/provider-pike/` (matching `packages/provider-pi/package.json` with exports `./client`, `./settings`, `./server`, and optional `./server/usage`), then wire **9 touchpoints**:

1. **`packages/contracts/src/model.ts`** (`#L129-L219`):
   - Add `PIKE_DRIVER_KIND = ProviderDriverKind.make("pike")`, entry in `DEFAULT_MODEL_BY_PROVIDER` (e.g., `"default"`), `PROVIDER_DISPLAY_NAMES` (`"Pike"`), and optionally `DEFAULT_TEXT_GENERATION_MODEL_BY_PROVIDER`.
2. **`packages/contracts/src/settings.ts`** (`#L1964-L1968`):
   - Add `"pike"` to `DEFAULT_DISABLED_PROVIDER_DRIVERS` if disabled by default (must match `PikeSettings.enabled` decoding default).
3. **`packages/client-runtime/package.json`** (`#L800-L804`) & **`packages/client-runtime/src/providerClients.ts`** (`#L11-L79`):
   - Add `"@t3tools/provider-pike": "workspace:*"` dependency and register `pikeClient` in `makeProviderClientRegistry([...])`.
4. **`apps/server/package.json`** (`#L50-L56`):
   - Add `"@t3tools/provider-pike": "workspace:*"`.
5. **`apps/server/src/provider/builtInDrivers.ts`** (`#L1-L43`):
   - Import `PikeDriver, type PikeDriverEnv`, add `PikeDriverEnv` to `BuiltInDriversEnv`, and append `PikeDriver` to `BUILT_IN_DRIVERS`.
6. **`apps/server/src/settingsSecrets.ts`** (`#L19-L42`):
   - Import `pikeClient` and add it to the `providerSecretFields` array so any secret-annotated fields in `PikeSettings` are redacted/stored cleanly.
7. **`apps/server/src/policy/managedProviders.ts`** (`#L18-L52`):
   - Import `pikeClient` and add it to `PACKAGED_CLIENTS` so enterprise `allowedDrivers`, `instances` pinning (`binaryPath`, `launchArgs`, `environment`), and `maxRuntimeMode` ceilings recognize `"pike"`.
8. **`apps/server/src/provider/model-manifest.json`** (`#L4-L124`):
   - Add a `compatibility` entry for `"driver": "pike"` (`t3CodeRange`, `recommendedRange`, `ranges`) so `ProviderHost.compatibility` can rate Pike binary versions cleanly instead of returning `"unknown"`.
9. **`apps/web/src/providerModels.ts`** (`#L17-L29`):
   - Add `"pike"` to `RUNTIME_MODEL_CATALOG_DRIVERS` because Pike resolves its **Model Catalog** dynamically at runtime (keeps selected model options from disappearing during refreshes).

> **Note on `ProviderRegistry.ts#L224-L263`**: No special-case branch is required in `shouldRetainMissingProviderModels` **if** `PikeDriver` follows the default contract stated at `ProviderRegistry.ts#L260-L262`: report `status: "ready"` only after a completed model listing; `warning`/`error` probes automatically retain previously cached models.

### 4.2 Optional Polish & Ecosystem Wiring

| Feature | Touchpoints in `t3code` |
|---|---|
| **Text generation fallback** | `packages/shared/src/serverSettings.ts#L64-L72` (`TEXT_GENERATION_FALLBACK_DRIVERS`) |
| **Provider list ordering** | `apps/server/src/provider/providerStatusCache.ts#L30-L38` (`BUILT_IN_DRIVER_ORDER`) |
| **Custom model editor presets & placeholder** | `apps/web/src/components/settings/customModelEditor.logic.ts#L96`, `ProviderModelsSection.tsx#L28` |
| **Usage analytics dashboard** | `packages/contracts/src/usage.ts#L16-L25` (`UsageProviderKind`), `apps/server/src/provider/builtInDrivers.ts#L44-L64` (`BUILT_IN_USAGE_DRIVERS`), `apps/web/src/components/usage/usageProviders.ts`, `apps/mobile*/src/features/usage/usageProviders.ts` |
| **Native session import** | `packages/contracts/src/agentSessions.ts#L5` (`AgentSessionSource`), `apps/server/src/project/AgentSessionScanner.ts`, `AgentSessionImporter.ts` |
| **Mobile context-chip icons & labels** | `apps/mobile/scripts/sync-context-chip-icons.mjs#L103`, `apps/mobile/src/lib/modelOptions.ts`, `apps/mobile-nitro/src/ui/icons/chipIcons.ts` |

---

## 5. Gaps & Extension Points in `t3code`'s Core Contract for Pike First-Class Features

Most of Pike's unique capabilities map surprisingly well onto existing `t3code` primitives, **with six concrete gaps/constraints** to account for in `#130`–`#133`:

1. **Thinking / Effort Options — *No Core Gap***:
   - `ProviderOptionDescriptor` (`type: "select"`, `role: "reasoning"`, `packages/contracts/src/model.ts#L24-L35`) is already first-class in `TraitsPicker.tsx`, `EffortGlyph.tsx`, and cross-provider handoff (`packages/client-runtime/src/handoff.ts#L131`). Pike can advertise its per-model thinking/effort levels dynamically from its **Model Catalog** (including `subProvider` grouping via `ServerProviderModel.subProvider` + `ServerProvider.subProviders`, `packages/contracts/src/server.ts#L93, L107-L112, L320`).
2. **`codemode` (**Script Execution** & **Script Store**) — *Presentation Gap in `OrchestrationV2TurnItem`***:
   - Exposing a composer toggle for `codemode` requires **no** contract change: a `BooleanProviderOptionDescriptor` (`{ id: "codemode", label: "Codemode", type: "boolean" }`) renders automatically in `TraitsPicker.tsx` (`modelTraits.ts#L167-L170`).
   - However, `OrchestrationV2TurnItem` (`orchestrationV2.ts#L2064-L2309`) has no `script_execution` variant. Pike must project **Script Execution** as either `dynamic_tool` (which supports arbitrary JSON `input`/`output` + `toolName: "codemode"`, but does not have dedicated code-block/exit-status presentation) or `command_execution` (which gets streaming `command_output.delta` and `exitCode`, but semantically implies a shell command). There is also no surface for **Script Store** key-value state inspection or deferred **Tool Exposure** discovery beyond `dynamic_tool` rows.
3. **Resident Daemon & Multi-Thread Session Multiplexing — *Lifecycle Semantics Nuance***:
   - `sessions.supportsMultipleProviderThreadsPerSession: true` lets T3 Code share a single `ProviderAdapterV2SessionRuntime` across all threads of one Pike instance (`Orchestrator.ts#L1929-L1934`), aligning naturally with a **Resident Daemon** hosting multiple **Resident Sessions**.
   - **Constraint 1 (Per-thread policy/cwd/MCP isolation)**: `openSession` receives only the *first* thread's `threadId`, `runtimePolicy`, and `modelSelection` (`ProviderAdapter.ts#L569-L579`). Subsequent threads share that `ProviderAdapterV2SessionRuntime` and pass their own `runtimePolicy` / `cwd` / `workspace` on `ensureThread` / `resumeThread` / `startTurn`. Therefore, a pooled Pike adapter **must** keep `runtimePolicy`, `cwd`, and MCP server wiring strictly **per-provider-thread (per Resident Session)**, never bound globally to `openSession`.
   - **Constraint 2 (Detached Background Jobs outliving T3 Code)**: `backgroundTasksEndWithProcess?: true` (`ProviderAdapter.ts#L800-L805`) tells T3 Code that releasing the session kills all background tasks. Because a **Resident Daemon** keeps **Background Jobs** running independently of a T3 client connection, `packages/provider-pike` must leave `backgroundTasksEndWithProcess` **unset** when connected to a **Resident Daemon**, and implement `hasPendingBackgroundWorkForThread`, `stopTask`, `awaitBackgroundTasks`, and `unloadThread` (distinguishing detach vs close).
   - **Positive match**: `t3code` already models detached shell commands via `command_execution.completionWake: "always"` (`orchestrationV2.ts#L2155`), `OrchestrationV2PendingBackgroundTask` (`kind: "command"`, `#L1288`), and `background_work.updated`, which maps cleanly onto Pike's **Background Job** / **Settled** vs. **Quiescent** lifecycle.
4. **Cache Plan, Cache Retention & Cache Routing Key — *Partial Telemetry Support, No Control-Plane Semantics***:
   - **Telemetry is well covered**: `OrchestrationV2ProviderTurnTokenUsage` already carries `cachedInputTokens`, `promptCacheTtlMs`, `promptCacheExpiresAt`, and `autoCompactThreshold` (`orchestrationV2.ts#L304-L315`), and `TurnTokenUsage` carries `cachedInputTokens` + `cacheCreationTokens` (`providerRuntime.ts#L59-L60`). Pike can populate these directly from its **Cache Plan** and **Model Runtime** stream usage so T3 Code's cache-expiry badge and idle compaction (`OrchestrationV2IdleCompaction`: `"beforeCacheExpires" | "onReturn"`, `orchestrationV2.ts#L1606`) work out of the box!
   - **Control-plane gap**: There is no core contract field for Pike's **Cache Routing Key** policy (`prefix-shared` vs. `session-isolated` vs. `disabled`) or cache retention lifetime, nor does `ProviderOptionDescriptor` have a `prefixInvalidating` / `sessionScoped` metadata flag to warn users when toggling an option mid-session will invalidate the frozen **Session Genesis** prefix. Today those controls must live in `PikeSettings` (instance-level) or generic `ProviderOptionDescriptor`s.
5. **Project Trust Handshake — *No Dedicated Request Kind***:
   - `t3code` has `ProviderRuntimeModeLimit` for folder settings restrictions, but no first-class `project_trust` runtime request kind separate from tool approvals (`ProviderRequestKind` only has `command`, `file-read`, `file-change`, `mcp-elicitation`, `permission`, `providerPolicy.ts#L49-L56`). As seen in `PiDriver` (`status.ts#L261-L271`), startup trust prompts can deadlock headless probes unless discovery explicitly runs trust-free (or uses `permission` / `user_input_request` at session start). Pike's headless wire protocol should cleanly separate unauthenticated/untrusted capability probing from workspace **Project Trust** authorization.
6. **Closed Literal Unions in `packages/contracts` for Analytics & Session Import**:
   - While `ProviderDriverKind` is an open branded string, `UsageProviderKind` (`packages/contracts/src/usage.ts#L16-L25`) and `AgentSessionSource` (`packages/contracts/src/agentSessions.ts#L5`) are closed `Schema.Literals` unions. Adding Pike to T3 Code's Usage Analytics or Agent Session Importer (to browse existing Pike **Session Store** `.jsonl` **Session Locators**) requires adding `"pike"` to those two contract literals in `t3code`.
