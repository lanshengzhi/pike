# Session, Frontend, and Config Codebase Weight and Cut-Lever Audit

- **Issue:** [#57](https://github.com/lanshengzhi/pike/issues/57) (Parent Map: [#54](https://github.com/lanshengzhi/pike/issues/54), Unblocks: [#62](https://github.com/lanshengzhi/pike/issues/62))
- **Audited commit:** `7464c51`
- **Scope:** `src/session/` + `include/pike/session/`, `src/frontend/` + `include/pike/frontend/`, and `src/config/` + `include/pike/config/`
- **Baseline:** **23,111 LOC** across **66 files** (**23.06%** of Pike's **100,222 LOC** production C++ across `src/` + `include/pike/`). Excluding `SessionMcpAttachment.{hpp,cpp}` (**779 LOC**, audited separately in #56), the directly actionable surface is **22,332 LOC**.

---

## 1. Executive Summary

| Layer | `src/` Files (LOC) | `include/` Files (LOC) | Total Files | Total LOC | % of Audited Scope | % of 100.2k Prod C++ | Realistic Cut Range (LOC) | Post-Cut LOC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`pike_session`** (`session`) | 30 (12,705) | 9 (1,791) | 39 | **14,496** | 62.7% | 14.5% | 4,900–5,810 *(excl. 779 MCP)* | ~8,685–9,595 *(~7,905–8,815 excl. MCP)* |
| **`pike_frontend`** (`frontend`) | 5 (3,142) | 2 (469) | 7 | **3,611** | 15.6% | 3.6% | 1,750–2,100 | ~1,510–1,860 |
| **`pike_config`** (`config`) | 10 (4,053) | 10 (951) | 20 | **5,004** | 21.7% | 5.0% | 3,230–3,605 | ~1,400–1,775 |
| **Total Audited** | **45 (19,900)** | **21 (3,211)** | **66** | **23,111** | **100.0%** | **23.1%** | **9,880–11,515** | **~11,595–13,230** |

**Key Finding:** Roughly **44%–52%** of the non-MCP surface (**9,880–11,515 LOC** in-scope, plus **~4,500+ LOC** of immediate downstream unlock in `src/tui/` and `src/cli/`) sits outside the essential `Headless Core` / `Session Channel` / `Read Model` kernel. The weight concentrates in four places:

1. **External v3 camelCase JSONL wire translation + `_pike` smuggling + dual in-memory store mirror** (`JsonlSessionCodec` + `JsonlSessionStore`: 2,851 LOC) — nearly half the persistence stack exists to bridge a foreign camelCase v3 JSONL schema and legacy v1/v2 formats rather than serializing Pike's own `snake_case` `Wire Struct`s, and `JsonlSessionStore` duplicates every method for an in-memory map already held by `ConversationHistory`.
2. **Optional session tree & management surface** (`SessionSearch`, `Import`/`Export`, `Fork`/`Clone`, branched DAG navigation, `BranchSummary`, `LabelRecord`: ~2,000–2,300 LOC in-scope, unlocking `src/tui/TreeOverlay.cpp` 1,647 LOC and `src/cli/SessionCliCommand.cpp` 137 LOC).
3. **Optional config/resource subsystems & TUI settings sprawl** (`Skills`, `PromptTemplates`, `Frontmatter`, `ProjectTrust`, `Themes`/`Keybindings` discovery, 30+ `TuiSettings` knobs, and `UserSettingsPatch` JSON AST rewriter: ~3,200–3,550 LOC in-scope).
4. **Interactive provider CRUD + live catalog/cycling/hot-reload orchestration** (`ProviderManager` 1,214 LOC + `ModelControls` / `ConfiguredRouterAdapter` / cold-probe & hot-reload machinery in `SessionChannel`: ~1,750–2,100 LOC in-scope, unlocking `src/cli/ProviderCommand.cpp` 1,258 LOC, `src/tui/ProviderOverlay.cpp` 1,032 LOC, and `src/tui/TuiProviders.cpp` 436 LOC).

All recommended cuts preserve every hard red line: `Headless Core` decoupling behind `SessionChannel` + `ReadModel` (`Apply(Base, Patches...) == Snapshot()`), `Aborted` first-class terminal outcomes (ADR-0003), single-threaded `epoll` determinism (ADR-0001), `-fno-exceptions -fno-rtti`, and ADR-0011 public-seam offline tests.

---

## 2. Exact File-by-File LOC Inventory (66 Files, 23,111 LOC)

Classification legend:
- **(a) Essential Kernel:** Required for `Headless Core`, `Prompt Run`, `Context Compiler`, core `Context Compaction`, linear append-only `Session Store`, `Session Channel`, `Read Model`, `RunOutcome` (ADR-0003), or core XDG/settings/credentials.
- **(b) Optional Product Feature:** Removable or radically simplifiable user-facing capability (branching/tree, session search/export/import/fork/clone, `Skills`, `PromptTemplates`, `ProjectTrust`, `ProviderManager`, `RunUserBash`, mid-session `/reload`, model cycling/hot-reload, TUI settings patcher).
- **(c) Shallow Wrapper / Duplication / Dead Code:** Fails the deletion test (single-impl virtual interfaces, thin pass-throughs, mirror structs, duplicate helpers, zero-caller symbols).
- **(MCP / #56):** `SessionMcpAttachment` — exact LOC recorded here; deep MCP audit deferred to #56.

### 2.1 `pike_session` — `src/session/` (30 files, 12,705 LOC) + `include/pike/session/` (9 files, 1,791 LOC) = **14,496 LOC**

| File | LOC | Primary Class | Notes / Exact Symbols |
| --- | ---: | --- | --- |
| `src/session/PromptRun.cpp` | 1,658 | **(a)** w/ **(b)** | Core `PromptRun` coroutine, `StreamedTurn`, `RecoveryPolicy`, tool batch, ADR-0003 `Finish`. Contains **(b)** ~310 LOC XML prompt-section parser/differ (`ParsePromptSectionsFromRendered`, `ApplyPromptDeltaContentToSections`, `FormatSystemPromptSectionDeltas`, `ResolveActivePromptSections`). |
| `src/session/SessionCoordinator.cpp` | 1,440 | **(a)** w/ **(b)** | Core command admission, `CommitRecords`, `PromptQueue`, background job bridge, `BuildInitialReadModel`. Contains **(b)** `SubmitSwitchBranch` (L1110–1209), `SubmitAppendBranchSummary` (L1211–1224, 0 prod callers), `SubmitSetEntryLabel` (L1233–1242), `SubmitUserBash`/`SubmitAbortUserBash` (L79–95, L920–1063). |
| `src/session/JsonlSessionCodec.cpp` | 1,430 | **(a)** w/ **(b)+(c)** | Core JSONL line encode/decode, heavily bloated by camelCase v3 mirror structs (`wire::*`, L69–191), `_pike` metadata smuggling (L40–67, L285–346), v1/v2 migration (L993–1014, L1256–1280), and `ExportSnapshotToJsonlFile` (L1339–1392). |
| `src/session/JsonlSessionStore.cpp` | 1,183 | **(a)** w/ **(b)+(c)** | Core append-only file store, bloated by **(c)** duplicated `if (!impl_->persisted)` `memory_sessions` branches in every method (~240 LOC) and **(b)** `ForkSession`/`CreateBranchedSession`/`CloneSession`/`SearchSessions`/`ImportJsonlFile` (L741–1013, L1082–1182). |
| `src/session/ContextCompaction.cpp` | 1,020 | **(a)** w/ **(b)+(c)** | Core `ContextCompaction::Compact`, digest builder, `StreamSummary`. Contains **(b)** `SummarizeBranch` & abandoned-branch LCA logic (~260 LOC: L75–108, L556–652, L706–722, L826–837, L871–899, L925–932) and **(c)** duplicated block token estimator (L944–993). |
| `src/session/SessionResourceSync.cpp` | 720 | **(b)** w/ **(a)+(c)** | Startup resource/settings sync (`InitializeResourcesForReadModel`, `RebuildSystemPromptForSnapshot`), **(b)** `SubmitSetProjectTrust`, `SubmitReloadResources` (`RunOffloadedResourceReload`), `SubmitUpdateUserSettings`, `SubmitManageMcp`, and **(c)** `ProjectResources` 1:1 mirror copy loop (L129–183). |
| `src/session/SessionMcpAttachment.cpp` | 685 | **(MCP / #56)** | Session-scoped MCP host & `McpRuntimePort` impl. Exact LOC recorded; deep audit in #56. |
| `src/session/ContextCompiler.cpp` | 643 | **(a)** | Stateless three-stage `ContextCompiler` (ADR-0002): frozen genesis, monotonic tool deltas, step-quantized `Observation Masking`, `CachePlan` breakpoints, user-message coalescing. |
| `include/pike/session/ReadModel.hpp` | 607 | **(a)** w/ **(b)+(c)** | Public `ReadModelBase`, 27 `ReadModelPatchPayload` variants, `SessionStats`, query helpers. Contains **(c)** 6 `Read*` config mirror structs (L49–90) and **(b)** patches/fields for branching, labels, export, fork, user bash, resources. |
| `src/session/ReadModel.cpp` | 602 | **(a)** w/ **(b)** | `ApplyReadModelPatchInPlace`, `ApplyReadModelPatches`, `ComputeSessionStats`, `ExtractLastAssistantText`. Contains **(b)** `UpdateLabel`, `ListForkableUserMessages`, `ListResourceCommands`, branch/export/user-bash patch arms. |
| `src/session/SessionLifecycleOps.cpp` | 533 | **(a)** w/ **(b)** | `SessionCoordinator::Open`, `Owned::OpenHistory`/`LoadHistory`, `PublishSessionReplaced`, `SubmitNewSession`, `SubmitResumeSession`. Contains **(b)** `Mode::kFork`, `SubmitForkSession`, `SubmitCloneSession`, `SubmitImportSession`, `SubmitExportSession` (L117–149, L301–497). |
| `src/session/SessionDirectory.cpp` | 521 | **(a)** w/ **(b)+(c)** | Core `ResolveSessionDir`, `EncodeSessionDirName`, `ListPersistedSessions`, `FindMostRecentSession`, `ResolveSessionPath`. Contains **(c)** duplicate `NormalizePath`/`PathsEqual`/`CurrentWorkingDirectory` (L79–111) and **(b)** global cross-workspace scan, `ExportSessionToJsonl`, `ImportSessionFromJsonl`, `SearchPersistedSessions` (L232–278, L345–520). |
| `src/session/ConversationHistory.cpp` | 433 | **(a)** w/ **(b)+(c)** | Core in-memory record list + store binding. Contains **(b)** DAG cursor/branching/labels (`MoveCursor`, `Fork`, `BranchLineage`, `labels_by_id_`) and **(c)** dead `BuildTree()` (L355–401, **0 callers**). |
| `include/pike/session/SessionCoordinator.hpp` | 340 | **(a)** w/ **(b)** | Public `SessionCoordinator`, `SessionOpenSpec`, `ReadModelSubscription`, `RecoveryConfig`, `McpRuntimePort`. |
| `src/session/SessionCoordinatorImpl.hpp` | 224 | **(a)** w/ **(c)** | Coordinator Pimpl struct. Contains **(c)** 15 `PromptRunHost` virtual overrides (L77–106). |
| `include/pike/session/ConversationRecord.hpp` | 220 | **(a)** w/ **(b)+(c)** | 13-alternative `ConversationRecord` variant + `kKind` static_assert. Contains **(b)** `BranchSummaryRecord`, `LabelRecord`, `UserBashRecord` and **(c)** dual flat+blocks fields on `AssistantTurnRecord`. |
| `src/session/SessionSearch.cpp` | 217 | **(b)** | Full-scan tokenized substring search (`ExtractSearchableText`, `SearchSessionSnapshots`, `BuildHighlightedSnippet`). |
| `include/pike/session/SessionCommand.hpp` | 213 | **(a)** w/ **(b)** | 28-alternative `SessionCommand` variant. 13 of 28 commands are optional product features (`SwitchBranch`, `AppendBranchSummary`, `SetEntryLabel`, `ForkSession`, `CloneSession`, `ImportSession`, `ExportSession`, `RunUserBash`, `AbortUserBash`, `SetProjectTrust`, `ReloadResources`, `UpdateUserSettings`, `SetQueueMode`). |
| `src/session/JsonlSessionStore.hpp` | 191 | **(a)** w/ **(b)** | Internal `JsonlSessionStore`, `SessionHeader`, `StoredRecord`, `SessionSnapshot`. |
| `src/session/GeneratedId.hpp` | 160 | **(a)** w/ **(c)** | SplitMix64, UUIDv7 `GenerateSessionId`, `GenerateShortHexId`, `FormatIsoTimestampMs`, plus **(c)** 65-LOC `ParseIsoTimestampMs` (only needed for ISO-string JSONL wire timestamps). |
| `include/pike/session/SessionDirectory.hpp` | 152 | **(a)** w/ **(b)** | Public session discovery/management/wire-encode facade (`SessionSummary`, `SessionSearchHit`, `ResolvedSessionPath`, 15 free functions). |
| `src/session/ConversationHistory.hpp` | 136 | **(a)** w/ **(b)+(c)** | `ConversationHistory`, `HistoryEntry`, `SessionContextSettings`, plus **(c)** dead `SessionTreeNode` / `BuildTree()` (L27–35, L104). |
| `src/session/ContextWindow.cpp` | 134 | **(a)** w/ **(c)** | `ResolveActiveWindow`, `CollectLineageEntries`, 4 record predicates. Tiny split TU; can fold into `ContextCompiler`/`ContextCompaction`. |
| `src/session/CompactionRunner.cpp` | 113 | **(c)** | Fails deletion test: 113-LOC 3-callback glue wrapper (`RunCompactionCommit`) with only 2 callers (`PromptRun.cpp`, `SessionCoordinator.cpp`). |
| `src/session/ContextCompaction.hpp` | 109 | **(a)** w/ **(b)** | `ContextCompaction` class + **(b)** `BranchSummaryRequest`/`BranchSummaryResult`/`SummarizeBranch`. |
| `src/session/ReadModelBroker.cpp` | 104 | **(a)** | **Passes deletion test.** Enforces ADR-0002 single-path `Publish()` + re-entrancy-safe `outbox_` + `LifetimeOwner` subscriber safety. |
| `include/pike/session/SessionMcpAttachment.hpp` | 94 | **(MCP / #56)** | Public `SessionMcpAttachment` RAII wrapper. Exact LOC recorded; deep audit in #56. |
| `src/session/RunOutcome.cpp` | 85 | **(a)** | Exhaustive ADR-0003 `RunOutcomeName`, `ClassifyRunOutcome`, `FormatStopReason` (hard red line). |
| `src/session/ContextCompiler.hpp` | 72 | **(a)** | `ContextCompiler` declaration & `Options`. |
| `src/session/PromptRunHost.hpp` | 68 | **(c)** | Fails deletion test: pure-virtual interface with **1 concrete impl** (`SessionCoordinator::Impl`) and **0 test mocks**. |
| `include/pike/session/CompactionConfig.hpp` | 63 | **(a)** | `CompactionConfig`, `CompactionPlan`, `CompactionSummarizer`, vision/mask constants. |
| `include/pike/session/RunOutcome.hpp` | 59 | **(a)** | Public ADR-0003 `RunOutcome` contract (hard red line). |
| `src/session/ReadModelBroker.hpp` | 58 | **(a)** | `ReadModelBroker` header (passes deletion test). |
| `src/session/JsonlSessionCodec.hpp` | 47 | **(a)** | Internal codec declarations. |
| `src/session/ContextWindow.hpp` | 45 | **(a)** w/ **(c)** | Internal `LineageEntry`, `ActiveWindow`, predicate declarations. |
| `include/pike/session/PromptQueue.hpp` | 43 | **(a)** | `PromptDelivery` (`kSteer`/`kFollowUp`) & `QueuedPrompt`. |
| `src/session/CompactionRunner.hpp` | 40 | **(c)** | Fails deletion test: header for `RunCompactionCommit`. |
| `src/session/SessionSearch.hpp` | 24 | **(b)** | Internal header for `SessionSearch`. |
| `src/session/ConversationRecord.cpp` | 10 | **(a)** | 1-line `ConversationRecordKind()` lookup into `kConversationRecordKinds`. |

### 2.2 `pike_frontend` — `src/frontend/` (5 files, 3,142 LOC) + `include/pike/frontend/` (2 files, 469 LOC) = **3,611 LOC**

| File | LOC | Primary Class | Notes / Exact Symbols |
| --- | ---: | --- | --- |
| `src/frontend/SessionChannel.cpp` | 1,732 | **(a)** w/ **(b)+(c)** | Core RAII composition root (`SessionChannel::Open`, `Submit`, `Subscribe`, `Snapshot`, `Loop`, fixed teardown order). Bloated by **(c)** `ConfiguredRouterAdapter` (L121–285, 165 LOC) + duplicate `BuildRouterConfig` (L287–328) and **(b)** `--models` scoping, cycling, hot-reload (`ReloadProvidersConfig`), live async refresh (`StartRefreshCatalog`), cold `/models` probe (`EnsureExecCatalogReadyImpl`), and model-family prefix guessing (`ExtractKnownProviderPrefix`). |
| `src/frontend/ProviderManager.cpp` | 980 | **(b)** w/ **(c)** | Interactive/CLI provider CRUD (`AddProvider`, `LoginProvider`, `LogoutProvider`, `RemoveProvider`, `ListProviders`, `DiscoverCatalog`, `StartProbe`/`ProbeProvider`, `TestProvider`, URL/env validators). Contains **(c)** duplicated `BuildCatalogConfig` (L98–132), `LoadSettingsWithSavedProjectTrust` (L71–96), and `LoadSettingsForDiscovery` (L872–897). |
| `src/frontend/ModelControls.hpp` | 318 | **(b)** | Pure model-scoping (`--models`), `PlanModelCycle`, `PlanThinkingCycle`, `ApplyCatalog` state holder owned solely by `SessionChannel`. |
| `include/pike/frontend/SessionChannel.hpp` | 235 | **(a)** w/ **(b)** | Public `SessionChannel` seam (ADR-0002/0007) + `ChannelSubscription`, `ToolFlags`, `Options`, `ModelCycleResult`, refresh/reload/cycle methods. |
| `include/pike/frontend/ProviderManager.hpp` | 234 | **(b)** | Public `ProviderManager` + 10 request/result DTO structs. |
| `src/frontend/ProviderConfigBridge.cpp` | 83 | **(c)** | Bridge helpers (`ConvertDeclaredModel`, `LoadStoredApiKeys`, `IsOfflineEnv`) shared only by `SessionChannel` and `ProviderManager`. |
| `src/frontend/ProviderConfigBridge.hpp` | 29 | **(c)** | Header for `ProviderConfigBridge.cpp`. |

### 2.3 `pike_config` — `src/config/` (10 files, 4,053 LOC) + `include/pike/config/` (10 files, 951 LOC) = **5,004 LOC**

| File | LOC | Primary Class | Notes / Exact Symbols |
| --- | ---: | --- | --- |
| `src/config/Settings.cpp` | 975 | **(a)** w/ **(b)+(c)** | Core `config.json` loader, heavily bloated by **(b)** 30+ `TuiSettings` knobs, `BoolOrString`/`NumberOrString` lenient `glz::meta` (L79–301), `ValidateConfigTreeKeys` + `DecodeObjectIsolated` O(K) per-field re-dump (L325–509), and `UserSettingsPatch` JSON AST mutator (`ApplyTuiPatchToJsonObject`/`ApplyPatchToJsonObject`/`UpdateUserSettings`, L591–781, L920–973) + **(c)** `ProviderEndpointWriteWire` mirror struct (L33–39). |
| `src/config/Skills.cpp` | 517 | **(b)** | Recursive `SKILL.md` discovery (6 search roots incl. ancestor `.agents/skills`), name/description validation, XML `<available_skills>` formatting, `/skill:<name>` on-demand expansion. |
| `src/config/PromptTemplates.cpp` | 478 | **(b)** | `prompts/*.md` discovery + Bash-style `ParseCommandArgs` quote tokenizer + `$1`/`$@`/`${N:-default}`/`${@:N:L}` `SubstituteTemplateArgs` expander. |
| `src/config/ContextFiles.cpp` | 438 | **(a)** w/ **(b)** | Core `AGENTS.md`/`CLAUDE.md` discovery (`DiscoverContextFiles`) and `BuildSystemPromptSections`/`RenderSystemPromptSections`. Contains **(b)** `FindGitPaths`/`FindShadowedContextFile` linked-worktree parser (L78–156) and `DiffSystemPromptSections` for `/reload` (L403–436). |
| `src/config/ProjectTrust.cpp` | 416 | **(b)** | Persistent `<config_dir>/trust.json` (`ProjectTrustStore` with `flock` + atomic write), ancestor trust lookup, `HasTrustRequiringProjectResources`, `GetProjectTrustOptions`, `ResolveProjectTrust`. |
| `src/config/ResourceLoader.cpp` | 373 | **(b)** w/ **(a)** | Orchestrator calling `LoadSettings` **twice** (L252 & L270) around `ResolveProjectTrust`, plus `DiscoverContextFiles`, `LoadSkills`, `LoadPromptTemplates`, `DiscoverThemes` (L24–84, L111–187), and `LoadKeybindings` (L189–227). |
| `src/config/AgentPaths.cpp` | 292 | **(a)** w/ **(c)** | Core XDG resolution (`Resolve{Config,Data,State}Dir`), `ExpandTilde`, `ResolvePath`, `CanonicalizePath`. Contains **(c)** dead `ResolveWorkspaceCandidatePath` + `IsPathWithinCanonical` + `StripWorkspaceCandidateSyntax` (0 prod callers, L35–37, L164–189) and 18 one-line path getters (L212–290). |
| `src/config/Frontmatter.cpp` | 276 | **(b)** | Custom YAML frontmatter parser (block scalars `|`/`>`, quoting, `GetString`/`GetBool`). Used **only** by `Skills.cpp` and `PromptTemplates.cpp`. |
| `include/pike/config/Settings.hpp` | 255 | **(a)** w/ **(b)** | `Settings`, `ProviderEndpointConfig`, `DeclaredModelConfig`, `CompactionSettings`, `RetrySettings`, plus **(b)** `TuiSettings` family (L84–154) and 40-field `UserSettingsPatch` (L208–250). |
| `src/config/ProviderCredentialStore.cpp` | 219 | **(a)** | Clean, fail-closed `0600` `provider-credentials.json` store with `flock` + symlink/mode checks (ADR-0008). |
| `include/pike/config/ProjectTrust.hpp` | 118 | **(b)** | `TrustDecision`, `ProjectTrustStore`, `ResolveProjectTrust`. |
| `include/pike/config/ContextFiles.hpp` | 107 | **(a)** w/ **(b)** | `ContextFile`, `SystemPromptSection`, `BuildSystemPromptOptions`, plus **(b)** `DiffSystemPromptSections`. |
| `include/pike/config/ResourceLoader.hpp` | 101 | **(b)** w/ **(a)** | `ThemeResource`, `KeybindingsResource`, `ResourceLoaderOptions`, `ResourceSnapshot`, `ResourceLoader`. |
| `include/pike/config/AgentPaths.hpp` | 95 | **(a)** w/ **(c)** | XDG & path utilities + dead `ResolveWorkspaceCandidatePath`/`IsPathWithinCanonical`. |
| `include/pike/config/Skills.hpp` | 78 | **(b)** | `Skill`, `LoadSkills`, `FormatSkillsForPrompt`, `ExpandSkillCommand`. |
| `src/config/ConfigUtil.hpp` | 69 | **(c)** | Thin wrappers around `pike::TrimAscii` and `pike::ReadFileToString` + `ReadSortedDirEntries`. |
| `include/pike/config/ProviderCredentialStore.hpp` | 65 | **(a)** | `ProviderCredential` Wire Struct & `ProviderCredentialStore`. |
| `include/pike/config/PromptTemplates.hpp` | 63 | **(b)** | `PromptTemplate`, `ParseCommandArgs`, `SubstituteTemplateArgs`, `LoadPromptTemplates`, `ExpandPromptTemplate`. |
| `include/pike/config/Diagnostics.hpp` | 35 | **(a)** | `DiagnosticSeverity`, `ResourceCollision`, `ResourceDiagnostic`. |
| `include/pike/config/Frontmatter.hpp` | 34 | **(b)** | `ParsedFrontmatter`, `ParseFrontmatter`, `StripFrontmatter`, `StripUtf8Bom`, `NormalizeNewlines`. |

---

## 3. Three-Way Functional Classification

### 3.1 (a) Essential `Headless Core` / `Session Channel` / `Read Model` Kernel (~10.5k–12.0k LOC target)

These modules implement Pike's non-negotiable architectural invariants (ADR-0001, ADR-0002, ADR-0003, ADR-0007, ADR-0010, ADR-0011):

- **Three-Stage Inference & Context Compilation:** `ConversationRecord` (core variants: `SessionGenesisRecord`, `RuntimeContextDeltaRecord`, `UserPromptRecord`, `AssistantTurnRecord`, `ToolExecutionRecord`, `ModelChangeRecord`, `ThinkingLevelChangeRecord`, `UsageRecord`, `CompactionBoundaryRecord`, `SessionInfoRecord`), `ContextCompiler` (643+72 LOC: prefix freezing, monotonic tool deltas, step-quantized `Observation Masking`, `CachePlan` breakpoints), and core `ContextCompaction` (~730 LOC after removing branch summaries).
- **Prompt Run & ADR-0003 `Aborted` Semantics:** `RunOutcome.{hpp,cpp}` (144 LOC, switch-exhaustive `ClassifyRunOutcome`/`FormatStopReason`), `PromptRun` core coroutine (~1,340 LOC after removing XML section re-parsing: streaming turn loop, `RecoveryPolicy` backoff + overflow compaction, `ToolPipeline` batch execution, `PromptQueue` steering/follow-up injection, `Aborted` partial-turn commit).
- **Session Coordinator & Single `ReadModel` Seam:** `ReadModelBroker.{hpp,cpp}` (162 LOC — enforces `Apply(Base, Patches...) == Snapshot()` with re-entrant `outbox_` safety), core `ReadModel.{hpp,cpp}` (`ReadModelBase`, `ApplyReadModelPatchInPlace`, `ComputeSessionStats`, `ExtractLastAssistantText`, split `turn_settled()` vs `quiescent()` for `Background Job`s per ADR-0010), core `SessionCoordinator` (command admission, `CommitRecords`, pipeline observers, background job wakeups/teardown).
- **Minimal Append-Only JSONL `Session Store`:** Lean `snake_case` `JsonlSessionCodec` (~400–500 LOC) + `JsonlSessionStore` (~400–500 LOC) + `ConversationHistory` linear list (~220 LOC) + `SessionDirectory` local resolution/list/delete/rename (~220 LOC).
- **In-Process `SessionChannel` Composition Root:** Core `SessionChannel` (~1,300–1,500 LOC: fixed RAII teardown order `coordinator -> mcp -> pipeline -> offload_pool -> adapter -> http_client -> loop`, `Submit`/`Subscribe`/`Snapshot`/`Loop`, `MockAdapter` + `ModelRouter` wiring, basic `SwitchModel`/`SetThinkingLevel`).
- **Core Config, Paths, Context Files & Credentials:** `AgentPaths` core XDG resolvers (~240 LOC), lean `Settings` (`config.json` read-only with strict Glaze reflection, ~380–450 LOC), `ContextFiles` (`AGENTS.md`/`CLAUDE.md` discovery + `BuildSystemPromptSections`, ~360 LOC), `ProviderCredentialStore` (284 LOC, fail-closed `0600` store).

### 3.2 (b) Optional Product Features (~9.2k–10.6k LOC in-scope)

1. **Branched Conversation Tree, Labels & Branch Summarization (~850–950 LOC in-scope; unlocks 1,647 LOC `src/tui/TreeOverlay.cpp`):**
   - `ConversationHistory` parent-pointer DAG (`MoveCursor`, `Fork`, `BranchLineage`, `labels_by_id_`, dead `BuildTree()`).
   - `ContextCompaction::SummarizeBranch` + `CollectAbandonedBranchEntries` + `BuildBranchSummaryPlan` (`ContextCompaction.cpp:75–108, 556–652, 706–722, 826–837, 871–899, 925–932`, ~285 LOC).
   - `SessionCommand` variants `SwitchBranch`, `AppendBranchSummary` (0 prod callers!), `SetEntryLabel`; `ConversationRecord` variants `BranchSummaryRecord`, `LabelRecord`; `ReadModel` `BranchSwitched`, `ReadLabel`, `lineage` indirection; `BranchSummarySettings`.
2. **Session Search, Export/Import, Fork/Clone & Global Cross-Workspace Scan (~1,150–1,350 LOC in-scope; unlocks 137 LOC `SessionCliCommand.cpp` + RPC/TUI handlers):**
   - `SessionSearch.{hpp,cpp}` (241 LOC): naive full-disk linear scan parsing every JSONL file into memory on every query.
   - `ForkSession`, `CreateBranchedSession` (re-chaining parent IDs & fixing `first_kept_record_id` around stripped labels), `CloneSession`, `ImportJsonlFile`, `ExportSnapshotToJsonlFile` across `JsonlSessionStore.cpp`, `JsonlSessionCodec.cpp`, `SessionDirectory.cpp`, and `SessionLifecycleOps.cpp`.
   - Global cross-workspace directory scan (`ListAllPersistedSessions`, `ResolveSessionPath` step 3, `FindSessionByExactId` global fallback).
3. **Config Resource Subsystems (`Skills`, `PromptTemplates`, `Frontmatter`, `ProjectTrust`, `Themes`/`Keybindings` in `pike_config` — ~2,450–2,645 LOC in-scope):**
   - `PromptTemplates.{hpp,cpp}` (541 LOC): custom Bash quote tokenizer (`ParseCommandArgs`) + `${@:N:L}`/`${N:-default}` shell-like expander.
   - `ProjectTrust.{hpp,cpp}` (534 LOC) + `SetProjectTrust` coordinator flow (~200 LOC): `trust.json` with `flock`, ancestor walk, 6 trust actions (`kTrust`, `kTrustParent`, `kTrustSessionOnly`, `kUntrust`, `kUntrustSessionOnly`, `kClear`), causing `ResourceLoader::Reload()` to read `config.json` **twice** on every startup.
   - `Skills.{hpp,cpp}` (595 LOC) + `Frontmatter.{hpp,cpp}` (310 LOC): recursive `SKILL.md` scanner across 6 directories (including ancestor `.agents/skills`), name validation, XML prompt injection, and `/skill:<name>` expansion. `Frontmatter` has **zero** callers outside `Skills` and `PromptTemplates`.
   - `Themes` & `Keybindings` discovery inside `pike_config`/`ReadModel` (`ResourceLoader.cpp:24–84, 111–227`, `ReadTheme`, `ReadKeybindings`, ~240 LOC): TUI-only files routed through `Headless Core` (`pike_config` → `SessionCoordinator` → `ReadModelBase`) purely to feed `pike_tui`.
4. **Interactive Provider Onboarding & Live Catalog/Cycling Machinery (`ProviderManager` + `SessionChannel` extras — ~1,750–2,100 LOC in-scope; unlocks ~2,726 LOC in `cli`/`tui`):**
   - `ProviderManager.{hpp,cpp}` (1,214 LOC): full CRUD + URL/env validators + `/models` HTTP probe + transactional credential rollback.
   - `ModelControls.hpp` (318 LOC) + `--models` CSV scoping, `CycleModel`, `CycleThinkingLevel`, `ReloadProviders` hot-reload, `RefreshModels`, `EnsureExecCatalogReadyImpl` cold-probe + background ETag refresh, and `ExtractKnownProviderPrefix` family heuristic copy inside `SessionChannel.cpp`.
5. **TUI Settings Sprawl & In-Place `config.json` Patcher (~750–900 LOC in-scope; unlocks `src/tui/SettingsOverlay.cpp`):**
   - 30+ TUI-specific settings (`TuiSettings`, `TerminalSettings`, `ImageSettings`, `MarkdownSettings`) housed inside `Headless Core` `pike_config`.
   - `UserSettingsPatch` (40+ optional fields) + `ApplyTuiPatchToJsonObject`/`ApplyPatchToJsonObject`/`UpdateUserSettings` JSON AST mutator + `UpdateUserSettings` `SessionCommand`.
   - `ValidateConfigTreeKeys` + `DecodeObjectIsolated` O(K) per-field JSON re-serialization probe + `BoolOrString`/`NumberOrString` lenient `glz::meta` coercions.
6. **Mid-Session `/reload` XML Prompt-Section Diffing & `OffloadPool` Reload (~550–700 LOC in-scope):**
   - `PromptRun.cpp:140–335, 745–882` (~310 LOC) hand-rolled XML `<tag>...</tag>` re-parser + `prompt_sections_by_record_id` cache + `ContextFiles.cpp:403–436` `DiffSystemPromptSections` exist solely to diff individual system prompt sections on mid-session `/reload`.
   - `SessionResourceSync.cpp` `RunOffloadedResourceReload` + `SubmitReloadResources` + `FinishReloadWithSnapshot` async cancellation plumbing.
   - `ContextFiles.cpp:78–156` (~80 LOC) `.git` file/`commondir` parser solely for nested linked git worktree `AGENTS.md` shadowing.
7. **Operator `!`/`!!` Shell Execution (`RunUserBash` — ~280–320 LOC in-scope):**
   - Separate `ProcDriver user_bash_procs` instance on `SessionCoordinator::Impl`, `SubmitUserBash`/`SubmitAbortUserBash` (`SessionCoordinator.cpp:79–95, 920–1063`), `UserBashRecord`, `UserBashOutputDelta`, `UserBashFinished` — duplicates subprocess execution already present in `pike_tools` `bash`.

### 3.3 (c) Shallow Wrappers, Redundant Seams, Duplication & Dead Code (Deletion Test Audit)

| Artifact / Symbol | File(s) & Lines | LOC | Why It Fails (or Passes) the Deletion Test |
| --- | --- | ---: | --- |
| **`ConversationHistory::BuildTree()` & `SessionTreeNode`** | `src/session/ConversationHistory.hpp:27–35,104`, `ConversationHistory.cpp:355–401` | ~60 | **DEAD CODE (0 callers)** anywhere in `src/`, `include/`, or `tests/`. `TreeOverlay.cpp` builds its tree directly from `ReadModelBase::records`. |
| **`AppendBranchSummary` command** | `include/pike/session/SessionCommand.hpp:63–68`, `SessionCoordinator.cpp:239,1211–1224,1307–1308` | ~25 | **0 production callers** in `src/cli/` or `src/tui/`. |
| **`ResolveWorkspaceCandidatePath` & `IsPathWithinCanonical`** | `include/pike/config/AgentPaths.hpp:35–47`, `AgentPaths.cpp:35–37,164–189` + dangling-symlink loop | ~75 | **0 production callers** anywhere in `src/` (only unit-tested in `tests/config/ConfigModuleTest.cpp`). `StripWorkspaceCandidateSyntax` is a 3-line wrapper around `pike::NormalizePathInput`. |
| **`PromptRunHost` virtual interface** | `src/session/PromptRunHost.hpp:1–68`, `SessionCoordinatorImpl.hpp:77–106` | ~100 | **Fails deletion test.** Pure-virtual interface with **1 concrete impl** (`SessionCoordinator::Impl`) and **0 test mocks**. `PromptRun` is already a nested struct `SessionCoordinator::Impl::PromptRun` in the same Pimpl. |
| **`CompactionRunner` (`RunCompactionCommit`)** | `src/session/CompactionRunner.{hpp,cpp}` | 153 | **Fails deletion test.** Only 2 callers (`PromptRun.cpp:972`, `SessionCoordinator.cpp:759`), wraps `ContextCompaction::Compact` behind 3 `std::function` callbacks just to commit + estimate post-tokens + publish. Inlining as one helper on `SessionCoordinator::Impl` saves ~95–105 LOC. |
| **`ConfiguredRouterAdapter` proxy** | `src/frontend/SessionChannel.cpp:121–285` | 165 | **Fails deletion test.** Full `ProviderAdapter` forwarding proxy around `ModelRouter` solely to arm an `EventLoop` idle timer. Moving idle-timeout into `ModelRouter` or `HttpClient` deletes all 165 LOC of proxy boilerplate. |
| **`BuildCatalogConfig` vs `BuildRouterConfig`** | `src/frontend/ProviderManager.cpp:98–132` vs `SessionChannel.cpp:287–328` | ~40 | **Verbatim duplication** converting `Settings::providers` into `ProviderRouteConfig` + `DeclaredModelEntry`. |
| **`JsonlSessionStore` in-memory `memory_sessions` mirror** | `src/session/JsonlSessionStore.cpp` (12 `if (!impl_->persisted)` branches) | ~240 | **Redundant duplication.** `ConversationHistory` already stores all entries in memory (`entries_`) and already has a `store_ == nullptr` path (`ConversationHistory.cpp:227–243`). Ephemeral `--no-session` never needs a parallel in-memory store. |
| **`SessionDirectory` path helpers** | `src/session/SessionDirectory.cpp:79–111` | ~35 | Duplicates `pike::config::ResolvePath` and `CurrentProcessCwd` from `AgentPaths.cpp` (`SessionDirectory.cpp` already links `pike_config` and calls `ExpandTilde`). |
| **`Read*` config mirror structs + `ProjectResources`** | `include/pike/session/ReadModel.hpp:49–90`, `SessionResourceSync.cpp:129–183` | ~100 | 6 near-identical mirror structs (`ReadContextFile`, `ReadSkill`, `ReadPromptTemplate`, `ReadTheme`, `ReadKeybindings`, `ReadResourceDiagnostic`) copied field-by-field from `pike::config::*` even though `ReadModel.hpp` already `#include "pike/config/Settings.hpp"`. Violates ADR-0005 / AGENTS.md Rule #5. |
| **Duplicated token estimators** | `src/session/ContextCompiler.cpp:41–99` vs `ContextCompaction.cpp:944–993` | ~60 | `EstimateContentBlocksTokens`/`EstimateAssistantBlocksTokens` copy-pasted verbatim inside `ContextCompaction::EstimateRequestTokens`. |
| **`AssistantTurnRecord` dual flat + `blocks` repr** | `ConversationRecord.hpp:68–84` + 5 consumers | ~120–150 | Stores both `text`/`text_signature`/`reasoning`/`reasoning_signature`/`tool_calls` AND `blocks`, forcing dual fallback code paths in `ContextCompiler`, `ContextCompaction`, `JsonlSessionCodec`, `ReadModel`, and `SessionSearch`. |
| **`ProviderEndpointWriteWire` mirror struct** | `src/config/Settings.cpp:33–39,591–621` | ~40 | Mirror struct for `ProviderEndpointConfig` solely to skip empty fields when writing `config.json`. |
| **`ConfigUtil.hpp` thin wrappers** | `src/config/ConfigUtil.hpp:21–37` | ~20 | `TrimAscii` (3-line forward to `pike::TrimAscii`) and `ReadTextFile` (12-line forward to `pike::ReadFileToString`). |
| **18 one-line path getters in `AgentPaths`** | `AgentPaths.cpp:212–290`, `AgentPaths.hpp:70–94` | ~105 | Trivial `ResolvePath("<literal>", dir)` wrappers (`UserConfigPath`, `ProjectConfigPath`, `TrustStorePath`, etc.); most disappear automatically when L4 cuts optional resources. |
| **`ReadModelBroker` *(KEEP)*** | `src/session/ReadModelBroker.{hpp,cpp}` | 162 | **PASSES deletion test.** Mechanically guarantees ADR-0002's `Apply(Base, Patches...) == Snapshot()` by sealing mutable `ReadModelBase` access and safely draining re-entrant `Publish()`/`Unsubscribe()` via `outbox_` + `LifetimeOwner`. |

---

## 4. Deep-Dive Complexity Analyses

### 4.1 Persistence, Directory, Search & Lifecycle Stack (**4,298 LOC**, or **5,027 LOC** with `ConversationHistory` + `GeneratedId`)

Exact constituent weights:
- `JsonlSessionCodec.{hpp,cpp}`: **1,477 LOC**
- `JsonlSessionStore.{hpp,cpp}`: **1,374 LOC**
- `SessionDirectory.{hpp,cpp}`: **673 LOC**
- `SessionLifecycleOps.cpp`: **533 LOC**
- `SessionSearch.{hpp,cpp}`: **241 LOC**
- *(Adjacent: `ConversationHistory.{hpp,cpp}` 569 LOC + `GeneratedId.hpp` 160 LOC = 729 LOC)*

**Where the complexity actually lives:**

1. **External v3 camelCase Schema Translation (`JsonlSessionCodec.cpp`, ~1,000+ of 1,430 LOC):**
   - **Mirror wire structs (L69–191, 123 LOC):** `wire::TokenCostWire`, `TokenUsageWire`, `ToolSchemaWire`, `ToolRefWire`, `ContentBlockWire`, `MessageWire`, `EntryWire`, plus a manual `glz::meta<ContentBlockWire>` mapping `tool_namespace -> "namespace"`. Every field is translated between Pike's `snake_case` domain records and a foreign camelCase v3 schema (`parentId`, `firstKeptEntryId`, `tokensBefore`, `toolCallId`, `toolName`, `isError`, `exitCode`, `fullOutputPath`, `excludeFromContext`, `deltaKind`, `toolsAdded`, `toolsRemoved`, `stopReason: "toolUse" <-> "tool_calls"`).
   - **`_pike` metadata smuggling inside `details` (L40–67, L285–346, ~90 LOC):** Because the external v3 `toolResult`, `compaction`, and `branch_summary` schemas lack fields for `arguments_json`, `error_code`, `error_message`, `spilled_output_path`, `raw_byte_size`, `compacted_record_count`, `kept_record_count`, and `source_branch_id`, `EncodeDetailsWithPikeMeta`/`DecodeDetailsWithPikeMeta` parse `details_json` into a `std::map<std::string, glz::raw_json>`, inject/extract a nested `_pike` object (wrapping non-object details under `_raw_details`), and re-serialize.
   - **Legacy v1/v2 & foreign-dialect tolerance (~220 LOC):** `GenerateDeterministicV1Id` FNV-1a + SplitMix64 ID synthesis for `header.version < 2` (L993–1014, L1256–1265); `skipped_parent_remap` 128-hop chain repair for unknown entry types (L1205–1216, L1277–1280); `ExtractSystemSectionsText` handling string, block array, AND `sections` map (L711–747); `tool_use`/`input` alias alongside `toolCall`/`arguments` (L802–810); `toolsRemoved` accepting both string and `{name}` object elements (L836–851); `JsonNumber = std::variant<int64_t, uint64_t, double>` + `SafeNumberToInt64` (L71, L262–283).
   - **Hand-rolled encoder + parallel decoder (L348–1126, ~780 LOC):** Every record type is manually encoded via `ObjJson(...)` and manually decoded via `DecodeMessage`/`DecodeEntry`. Using Glaze reflection directly on tagged `snake_case` `Wire Struct`s (ADR-0005 / Rule #5) eliminates both the mirror structs and ~70% of the codec code.
   - **Downstream wire-encode coupling (`SessionDirectory.hpp:137–150`):** `EncodeSessionHeaderJson`, `EncodeSessionEntryJson`, and `EncodeSessionMessageJson` are called by `src/cli/PrintMode.cpp`, `src/cli/JsonEventStream.cpp`, and `src/cli/RpcMode.cpp` — migrating these 3 helpers to the new `snake_case` wire structs keeps `--mode json` / `--mode rpc` single-sourced.

2. **Dual Persisted / In-Memory Store Implementation (`JsonlSessionStore.cpp`, ~610+ LOC of waste):**
   - **12 duplicated `if (!impl_->persisted)` branches (~240 LOC):** `EnsureSessionFile`, `CreateSessionWithRecord`, `Append`, `AppendBatch`, `LoadSession`, `ListSessions`, `ForkSession`, `CreateBranchedSession`, `CloneSession`, `DeleteSession`, `SearchSessions`, `ImportJsonlFile` all re-implement the entire operation against `std::unordered_map<std::string, SessionSnapshot> memory_sessions`. Because `ConversationHistory` already maintains `entries_` in memory and already supports `store_ == nullptr` (`ConversationHistory.cpp:227–243`), ephemeral `--no-session` only needs `store == nullptr`.
   - **4 copy-pasted whole-file rewrite loops (~370 LOC):** `ForkSession` (L741–812), `CreateBranchedSession` (L814–943, including label stripping and `first_kept_record_id` remapping), `CloneSession` (L945–1013, reordering active cursor to EOF), and `ImportJsonlFile` (L1126–1181) each repeat ID validation, header assembly, record serialization, `WriteNewFileExclusive`, and cache seeding.

3. **Full-Scan Directory & Search Layer (`SessionDirectory.cpp` 521 LOC + `SessionSearch.cpp` 217 LOC):**
   - `ListSessions` (`JsonlSessionStore.cpp:723–738`) and `SearchSessions` (`JsonlSessionStore.cpp:1098–1110`) read and **fully parse every `.jsonl` file in the directory** (every message and tool output) just to list session summaries or run substring search! Even `ResolveSessionPath` calls `ListPersistedSessions` and then `ListAllPersistedSessions` across **every workspace directory** under `<data_dir>/sessions/` (L321–367).
   - `SessionSearch.cpp` (217 LOC) does pure in-memory substring matching with no index, duplicating `AssistantTurnRecord` text/block extraction (`ExtractSearchableText`, L107–149).

4. **Coordinator Lifecycle Duplication (`SessionLifecycleOps.cpp`, 533 LOC):**
   - `SubmitForkSession` (L301–375), `SubmitCloneSession` (L377–431), `SubmitImportSession` (L433–467), and `SubmitExportSession` (L469–497) account for **~200 LOC** (plus `Mode::kFork` L117–149 = **~230 LOC**), each repeating `HistoryEntry -> StoredRecord` conversion loops (`Clone` L398–411 and `Export` L477–490 are verbatim duplicates!) and dual `persisted` vs `detached` branches.

### 4.2 Frontend Hosting & Provider Management Stack (**3,611 LOC**: `SessionChannel.cpp` 1,732 + `ProviderManager.cpp` 980 + `ModelControls.hpp` 318 + headers/bridge 581)

**Where the complexity actually lives:**

1. **`ProviderManager.{hpp,cpp}` (1,214 LOC — 33.6% of `pike_frontend`):**
   - Implements a complete CLI/TUI provider onboarding & management backend: URL/IPv6/loopback/insecure-HTTP validation (`ValidateAndNormalizeUrl`, L148–230), provider & POSIX env-var name validation (L232–278), protocol inference (L280–297), live `/models` probe (`StartProbe`/`ProbeProvider`/`StartTestProvider`/`TestProvider`, L383–586), transactional `AddProvider` with credential rollback on `config.json` write failure (L588–716), `LoginProvider`/`LogoutProvider`/`RemoveProvider` (L718–785), `ListProviders` (L299–330), and `DiscoverCatalog` (L901–978).
   - **Duplication against `SessionChannel` and `ResourceLoader`:**
     - `BuildCatalogConfig` (`ProviderManager.cpp:98–132`) duplicates `BuildRouterConfig` (`SessionChannel.cpp:287–328`).
     - `LoadSettingsWithSavedProjectTrust` (`ProviderManager.cpp:71–96`) duplicates `ResourceLoader::Reload()` steps 1–3 (`ResourceLoader.cpp:250–270`).
     - `LoadSettingsForDiscovery` (`ProviderManager.cpp:872–897`) instantiates a full `ResourceLoader` (scanning skills, prompts, themes, keybindings, context files!) **just** to extract `snap->settings.merged`!
   - **Downstream footprint:** `ProviderManager` drives `src/cli/ProviderCommand.cpp` (**1,258 LOC**), `src/tui/ProviderOverlay.cpp` (**1,032 LOC**), and `src/tui/TuiProviders.cpp` (**436 LOC**) — **2,726 LOC** of downstream UI/CLI code built atop this 1,214-LOC engine.

2. **`SessionChannel.{hpp,cpp}` (1,967 LOC) + `ModelControls.hpp` (318 LOC) = 2,285 LOC:**
   - **Essential RAII composition root (~800–900 LOC):** `SessionChannel::Impl` member destruction order (`coordinator -> mcp -> pipeline -> offload_pool -> adapter -> http_client -> loop`), `Open()` wiring (`EventLoop`, `HttpClient`, `OffloadPool`, `ToolPipeline`, `SessionMcpAttachment`, `SessionCoordinator`), and thin forwarding of `Loop()`, `Snapshot()`, `LastRunError()`, `Submit()`, `Subscribe()`, `ActiveToolNames()`.
   - **`ConfiguredRouterAdapter` proxy (L121–285, 165 LOC):** Entire `ProviderAdapter` subclass forwarding 7 virtual methods solely to maintain a `StreamWatch` idle-timeout `EventLoop` timer. Belongs directly in `ModelRouter` or `HttpClient`.
   - **Model scoping, cycling, fallback, cold-probe & hot-reload (~1,080 LOC):**
     - `ModelControls.hpp` (318 LOC): `--models` scoped-model subsetting, `PlanModelCycle`, `PlanThinkingCycle`, `ApplyCatalog` re-filtering.
     - `SelectCliModelPattern` + `ApplyModelAndThinkingSelection` (`SessionChannel.cpp:681–848`, 168 LOC): 3-tier resolution across CLI pattern, `:<thinking>` suffix, scoped models, saved default, and unmanaged mock fallback.
     - `SelectFallbackModelAfterRefresh` + `ApplyRefreshedCatalog` (`SessionChannel.cpp:888–1001`, 114 LOC): reactive model-drop fallback when a hot-reloaded provider removes the active model.
     - `ExtractKnownProviderPrefix` + `ResolveCandidateExecProvider` + `ResolveActiveExecProvider` + `EnsureExecCatalogReadyImpl` (`SessionChannel.cpp:1003–1239`, 237 LOC): duplicates `claude-`/`gpt-`/`o1`/`o3`/`o4`/`codex-`/`gemini-` provider prefix heuristics (already owned by `pike_ai`) and runs a synchronous 1,500ms cold `/models` probe or stale background ETag refresh for headless `-p` mode.
     - `ReloadProvidersConfig` + `StartRefreshCatalog` + `CatalogSubscriber` pub-sub (`SessionChannel.cpp:419–433, 1240–1376, 1522–1535, 1616–1661`, ~215 LOC): second subscription system (`ChannelSubscription`) parallel to `ReadModelSubscription`, solely to notify TUI overlays when `/provider` hot-reloads `config.json`.
     - `--api-key` target provider inference (`ApplyApiKeyToRouterConfig`, `ExtractKnownProviderPrefix` static overload, `ResolveApiKeyOverrideTarget`, L488–568, 81 LOC). Note: `SessionChannel.cpp` even has **two** separate functions named `ExtractKnownProviderPrefix` (L509 static, L1003 member)!

---

## 5. Ranked Cut & Consolidation Levers

All estimates below are **strictly non-overlapping within the 23,111 LOC audited scope** (excluding `SessionMcpAttachment` 779 LOC, audited in #56). Downstream `cli`/`tui` savings are listed separately so #54 does not double-count.

| Rank | Lever | Target Files / Modules | Est. In-Scope Savings (LOC) | Risk | ADR-0002 / ADR-0007 Impact | Downstream Unlock (Out of Scope) |
| --- | --- | --- | ---: | --- | --- | --- |
| **L1** | **Native `snake_case` JSONL Wire Structs + drop `InMemory` store mirror** | `JsonlSessionCodec`, `JsonlSessionStore`, `SessionDirectory` path helpers | **1,550–1,850** | Low | **ADR-0007 §2 (breaking):** drops camelCase v3 & v1/v2 migration; uses single `snake_case` Glaze Wire Structs (strengthens ADR-0005). **ADR-0002:** preserved. | Minor updates in `JsonEventStream.cpp` / `RpcMode.cpp` |
| **L2** | **Cut optional session ops (`SessionSearch`, `Export`/`Import`, `Fork`/`Clone`, global scan)** | `SessionSearch`, `JsonlSessionStore`, `SessionDirectory`, `SessionLifecycleOps`, `ReadModel`, `SessionCommand` | **1,150–1,350** | Low | **ADR-0007 §2 (amend):** keeps append-only JSONL + `--continue` + `--session <id\|path>` + local list/delete/rename; drops search/export/import/fork/clone. **ADR-0002:** preserved. | `src/cli/SessionCliCommand.cpp` (137), fork/clone in `RpcMode.cpp` & `TuiCommands.cpp` |
| **L3** | **Linear history: cut DAG branching, `LabelRecord`, `BranchSummary`** | `ConversationHistory`, `ContextCompaction::SummarizeBranch`, `SessionCoordinator`, `ReadModel`, `SessionCommand`, `ConversationRecord` | **850–950** | Med | **ADR-0002 & ADR-0007 §2 (breaking):** linear append-only records (no `parentId` DAG, `BranchSummaryRecord`, `LabelRecord`, `BranchSwitched`, `lineage` indirection). Preserves three-stage compilation & `ReadModel` invariant. | Deletes `src/tui/TreeOverlay.cpp` (**1,647 LOC**) + `/tree`/`/label` commands |
| **L4** | **Cut optional config resources (`PromptTemplates`, `ProjectTrust`, `Skills`+`Frontmatter`, `Themes`/`Keybindings` in `pike_config`)** *(modular: L4a–L4d)* | `PromptTemplates`, `ProjectTrust`, `Skills`, `Frontmatter`, `ResourceLoader`, `Settings`, `SessionResourceSync`, `ReadModel` | **2,450–2,645** *(L4a 600–635; L4b 700–720; L4c 950–1,025; L4d 200–245)* | Low–Med | **ADR-0007 §3 (amend):** narrows declarative resource surface to `config.json` + `AGENTS.md`/`CLAUDE.md` (+ MCP per #56). **ADR-0002:** *strengthened* by removing TUI-only `themes`/`keybindings` from `ReadResources`. | CLI flags & TUI startup/completion/trust-prompt wiring |
| **L5** | **Cut `ProviderManager` + simplify `SessionChannel` model cycling/scoping/hot-reload/cold-probe + delete `ConfiguredRouterAdapter`** | `ProviderManager`, `ModelControls`, `SessionChannel`, `ProviderConfigBridge` | **1,750–2,100** | Med | **ADR-0008 (amend):** removes interactive `/provider` CRUD & live hot-reload/scoping; uses `config.json` + env vars + `ProviderCredentialStore`. **ADR-0002 & ADR-0007 §3:** preserved (`SessionChannel` remains sole RAII frontend seam). | `ProviderCommand.cpp` (**1,258**), `ProviderOverlay.cpp` (**1,032**), `TuiProviders.cpp` (**436**) = **2,726 LOC** |
| **L6** | **Flatten `Settings` + drop `UserSettingsPatch` JSON AST rewriter & TUI knobs** | `Settings.{hpp,cpp}`, `SessionResourceSync::SubmitUpdateUserSettings`, `SessionCommand` | **750–900** | Low | **Breaking config schema simplification** (allowed by #54). **ADR-0002:** *strengthened* (removes 30+ TUI settings from `Headless Core` `pike_config`). **ADR-0005:** removes `ProviderEndpointWriteWire` mirror. | `src/tui/SettingsOverlay.cpp` write-back handlers |
| **L7** | **Cut mid-session `/reload` XML section-diffing, `OffloadPool` reload & git-worktree `AGENTS.md` parser** | `PromptRun` (L140–335, L745–882), `SessionResourceSync`, `ContextFiles` | **550–700** | Low | **ADR-0002:** preserves `SessionGenesisRecord` frozen prefix & `RuntimeContextDeltaRecord` (for background jobs & tool-search); removes mid-session disk `/reload` section diffing. | Removes `/reload` command wiring |
| **L8** | **Deletion-test cleanup (`PromptRunHost`, `CompactionRunner`, dead `AgentPaths`, dedup token estimator, single `AssistantTurnRecord` repr, `Read*` mirrors, `ParseIsoTimestampMs`)** | `PromptRunHost`, `CompactionRunner`, `ContextCompiler`/`Compaction`/`Window`, `ConversationRecord`, `ReadModel`, `GeneratedId`, `AgentPaths`, `ConfigUtil` | **550–700** | Very Low | **Zero ADR breakage.** Pure mechanical simplification; enforces ADR-0005 single-SSOT rule. | None |
| **L9** | **Cut operator `!`/`!!` `RunUserBash` & `UserBashRecord` *(optional)*** | `SessionCoordinator`, `ReadModel`, `SessionCommand`, `ConversationRecord`, `ContextCompiler`/`Compaction` | **280–320** | Low | **ADR-0002 (minor):** removes `UserBashRecord`, `RunUserBash`, `AbortUserBash`, `UserBashOutputDelta`, `UserBashFinished` and second `ProcDriver`. Agent `bash` tool (ADR-0010) unaffected. | TUI `!`/`!!` shortcut & RPC `bash` handler |
| **Total** | **L1–L9 Combined (Non-Overlapping)** | **All 3 Audited Layers** *(excl. 779 LOC MCP #56)* | **9,880–11,515** | — | **Preserves ADR-0001, ADR-0002 core, ADR-0003, ADR-0007 §1/§3 core, ADR-0010, ADR-0011** | **~4,500+ LOC** direct unlock in `cli`/`tui` |

### 5.1 Lever Details & Sequencing Notes

1. **Zero-Regret Foundation First (L8 + L1 + L6 → ~2,850–3,450 LOC):**
   - **L8** (550–700 LOC) has zero product-feature loss and can land immediately (deleting `BuildTree()`, `AppendBranchSummary`, `ResolveWorkspaceCandidatePath`/`IsPathWithinCanonical`, `PromptRunHost.hpp`, `CompactionRunner`, duplicated token estimation, and `Read*` mirror structs).
   - **L1** (1,550–1,850 LOC) replaces `JsonlSessionCodec.cpp` (1,430 LOC) with direct Glaze `snake_case` Wire Structs (~400–500 LOC) and strips `JsonlSessionStore`'s `memory_sessions` mirror (~240 LOC) so `--no-session` simply passes `store_ = nullptr` to `ConversationHistory`.
   - **L6** (750–900 LOC) reduces `Settings.{hpp,cpp}` (1,230 LOC → ~400–500 LOC) by replacing custom `BoolOrString`/`NumberOrString` `glz::meta` + O(K) per-field re-dumping + 40-field `UserSettingsPatch` with a lean strict `Settings` struct, leaving TUI preferences out of `Headless Core`.

2. **High-Leverage Product Scope Cuts for #62 (L2 + L3 + L4 + L5 → ~6,200–7,045 LOC in-scope + ~4,500+ LOC downstream):**
   - **L2** (1,150–1,350 LOC) trims `Session Store` to its true standalone core: append-only per-workspace JSONL, `-c`/`--continue`, `--session <id|path>`, local list/delete/rename. Users who want search or export/import already have `rg` and plain `.jsonl` files on disk.
   - **L3** (850–950 LOC in-scope + 1,647 LOC `TreeOverlay.cpp`) collapses `ConversationHistory` from a parent-pointer DAG with bookmarks and LLM branch-abandonment summaries into a simple append-only linear `std::vector<HistoryEntry>`. This also simplifies `ReadModelBase` (dropping `lineage`, `labels`, `active_cursor`, `BranchSwitched`).
   - **L4** (2,450–2,645 LOC) is cleanly **modular** for #62:
     - Cutting **L4a (`PromptTemplates`, 600–635 LOC)** and **L4b (`ProjectTrust`, 700–720 LOC)** and **L4d (`Themes`/`Keybindings` out of `pike_config`/`ReadModel`, 200–245 LOC)** saves **~1,500–1,600 LOC** even if `Skills` is kept.
     - Cutting **L4c (`Skills` + `Frontmatter`, 950–1,025 LOC)** additionally eliminates the entire YAML frontmatter parser (`Frontmatter.{hpp,cpp}` has no other callers).
   - **L5** (1,750–2,100 LOC in-scope + 2,726 LOC `cli`/`tui`) is the single biggest cross-layer lever in `pike_frontend`: replacing `ProviderManager` + `ModelControls` + live hot-reload/scoping/cold-probe with declarative `config.json` + env vars (+ optional 150-LOC `ProviderCredentialStore` CLI helper) cuts `pike_frontend` by >50% while keeping `SessionChannel` intact as the ADR-0002/0007 RAII seam.

3. **Targeted Trim & Optional Cut (L7 + L9 → ~830–1,020 LOC):**
   - **L7** (550–700 LOC) eliminates the fragile 310-LOC XML `<section>` re-parser in `PromptRun.cpp` and `OffloadPool` reload pipeline in `SessionResourceSync.cpp` by loading static resources once at session open.
   - **L9** (280–320 LOC) is a clean binary decision for #62: keep `!`/`!!` interactive shell execution or drop it in favor of the agent `bash` tool / normal shell suspension (`Ctrl+Z`).

---

## 6. Hard Red-Line Verification Matrix

| Red Line | Preserved Under L1–L9? | Verification / Boundary Notes |
| --- | :---: | --- |
| **`Headless Core` decoupled via `SessionChannel` / `ReadModel`** | **Yes (strengthened)** | `SessionChannel`, `ReadModelBroker`, `ReadModelBase`, `ReadModelPatch`, `Apply(Base, Patches...) == Snapshot()` all remain intact; L4d + L6 actually *remove* TUI-only `themes`/`keybindings`/`TuiSettings` leakage from `Headless Core`. |
| **ADR-0003 `Aborted` first-class terminal outcome** | **Yes** | `RunOutcome.{hpp,cpp}` (144 LOC), cancellation-outranks-error priority, non-transient `kCancelled` in `RecoveryPolicy`, and `PromptRun::Finish` partial-turn commit are untouched. |
| **Single-threaded `epoll` determinism (ADR-0001)** | **Yes** | All remaining I/O, timers, coroutines (`pike::Task<T>`), `ProcDriver`, and `SessionChannel` teardown order remain single-threaded on `EventLoop`. |
| **`-fno-exceptions -fno-rtti` & RAII** | **Yes** | All simplifications keep `pike::Result<T>`, `std::visit`, `UniqueFd`, `LifetimeOwner`/`WeakHandle`, and zero exceptions/RTTI. |
| **ADR-0011 public-seam offline tests** | **Yes** | Cuts remove features whose tests vanish alongside them (`ConfigModuleTest`, `ProviderManagerTest`, branch/fork/search tests); core offline `MockAdapter` + `TempDir` + `SessionChannel` public-seam testing stays untouched. |
