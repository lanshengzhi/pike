# L2 Research: Session Core Engine, State Machines, and Boundary Audit

- **Ticket:** [#219](https://github.com/lanshengzhi/pike/issues/219) (for map [#217](https://github.com/lanshengzhi/pike/issues/217))
- **Commit audited:** `f00e9d0e10d9449f7e4acb1a9c25c0a6cdb70339` (`origin/main`)
- **Primary ADRs & contracts:** `GLOSSARY.md`, `ADR-0005`, `ADR-0007`, `ADR-0009`, `ADR-0011`, `ADR-0012`, `ADR-0013`, `ADR-0014`, `scripts/check_architecture_rules.py`
- **Scope:** `include/pike/session/` (11 public headers, 2,556 LOC), `include/pike/session/internal/` (2 headers, 324 LOC), `src/session/` (23 C++ files, 18,199 LOC — 15 `.cpp` + 8 `.hpp`), plus `src/session/export_html/` (7 asset/vendor/license files, 4,524 LOC). Total non-vendor C++: **21,079 LOC across 36 files** (grand total with assets: **25,603 lines**).

## Executive Summary

Pike's `session` layer has strong core invariants—single-threaded event-loop discipline, immutable **Session Genesis**, explicit `PromptPrefix` ownership, snake_case JSONL v4 Wire Structs, `AdvisoryFileLock` exclusivity, and structured `InteractionQueue` re-entrancy guards—but concentrates too many orthogonal responsibilities into four over-budget monoliths sitting within **10–83 lines** of their `FILE_LINE_BUDGETS` ratchets in `scripts/check_architecture_rules.py:59-84`:

| File | LOC | Ratchet Budget | Headroom |
| --- | ---: | ---: | ---: |
| `src/session/SessionCoordinator.cpp` | 4,089 | 4,100 | **11** |
| `src/session/ContextPipeline.cpp` | 2,953 | 3,000 | **47** |
| `src/session/SessionStore.cpp` | 2,417 | 2,500 | **83** |
| `src/session/SessionCodec.cpp` | 2,190 | 2,200 | **10** |

No `P0` correctness/security defects were found in this static audit. The audit identifies:

- **P1 (6 findings):** Cross-layer leakage & duplicate public/private seams, **redundant disk reload / double `emplace` defect**, conflated monoliths right at ratchet ceilings, fragile heuristic/vendor hardcoding in `session`, duplicated lineage/fork & POSIX line-framing logic, and the `SessionHtmlExport` parallel camelCase serializer.
- **P2 (11 findings):** Single-layer headers sitting outside `internal/`, the 2 `ENV_READ_BUDGETS` `getenv("PIKE_SESSION_DIR")` sites, stale `ADR-0011` / Pi / pre-`ADR-0009` remnants, duplicate `weak.Alive()` guard, stray `observation_masking_latched` flag, ad-hoc `/compact`/`/reload`/`/trust` parsing, and test-only public encoders.
- **Trade-offs (4 findings):** Direct `cli`/`tui` includes of pure value headers, `ReadModel` stringified enums, `WriteSessionEntryJson` reuse by `HostProtocol`, and `export_html` vendored Pi assets.

---

## 1. Design Intent & Module Map

### 1.1 Public headers (`include/pike/session/`, 11 files, 2,556 LOC)

| File | LOC | Role | External Consumers (non-`session/` files) |
| --- | ---: | --- | ---: |
| `RunOutcome.hpp` | 18 | Pure enum `RunOutcome` (`kCompleted \| kAborted \| kError`). | 2 (`HostProtocol.cpp`, `PrintMode.cpp`) |
| `PromptQueue.hpp` | 41 | Pure value types `PromptDelivery`, `QueuedPrompt`. | 2 (`HostProtocol.cpp`, `TuiController.hpp`) |
| `CompactionConfig.hpp` | 78 | `CompactionConfig` + `kEstimatedTokensPerImage = 1200`. | **0** (only `SessionCoordinator.hpp`, `SessionSettings.hpp`, `SessionInternal.hpp`) |
| `ObservationMasking.hpp` | 83 | `ObservationMaskingConfig`, `ObservationMaskingResult`, `ShouldMaskObservations`, `MaskStaleToolOutputs`. | **0** (only `CompactionConfig.hpp`, `PromptRun.cpp`, `ContextPipeline.cpp`, 1 unit test) |
| `Interaction.hpp` | 113 | Pure value sum types for `ToolApproval` / `McpElicitation` requests and resolutions. | 4 (`HostProtocol.cpp`, `ApprovalPrompt.cpp`, `QuestionPrompt.cpp`, `SessionActivity.cpp`) |
| `SessionDirectory.hpp` | 179 | Directory resolution, listing, search, rename, delete, export/import, `ForkPersistedSessionSnapshot`, and JSONL v4 encoding entrypoints. | 10 (`AgentsMode`, `CliApp`, `DaemonCommand`, `HostProtocol`, `OverlayEngine`, `TuiCommands`, `TuiController`, tests) |
| `SessionSettings.hpp` | 214 | `SessionSettings` precedence owner (`ADR-0012`): session override > branch history > `config.json` > default. | **0** (only `SessionCoordinator.hpp`, `SessionInternal.hpp`, `SessionSettings.cpp`) |
| `SessionCommand.hpp` | 306 | 34-alternative `SessionCommand` variant (with compile-time unique `kKind` check). | 15 (`SessionChannel`, `AgentPool`, `cli/*`, `tui/*`, tests) |
| `ConversationRecord.hpp` | 324 | 17-alternative `ConversationRecord` variant + `ToolSelectionDelta` + `variant_detail::MakeVariantKinds`. | 8 (`AgentPool`, `DaemonCommand`, `GenerateCommand`, `HostProtocol`, `PrintMode`, `TranscriptView`, test helpers) |
| `SessionCoordinator.hpp` | 386 | Runtime engine seam: `SessionOpenSpec`, `ReadModelSubscription`, `SessionMcpConfig`, `SessionCoordinator`. | 6 (`SessionChannel.hpp`, `SessionSpec.hpp`, `PikeBench.cpp`, test helpers/hooks) |
| `ReadModel.hpp` | 814 | `ReadModelBase`, 38-alternative `ReadModelPatchPayload`, `ApplyReadModelPatchInPlace`, telemetry/stats helpers, `ListForkableUserMessages`, `ListResourceCommands`. | 21 (`HostProtocol`, `SessionChannel`, `AgentPool`, `cli/*`, `tui/*`, tests) |

### 1.2 Internal headers (`include/pike/session/internal/`, 2 files, 324 LOC)

| File | LOC | Role |
| --- | ---: | --- |
| `InteractionQueue.hpp` | 105 | FIFO serializer for open **Interaction Requests** (`ToolApproval` + `McpElicitation`) with `LifetimeOwner` re-entrancy protection. |
| `PromptPrefix.hpp` | 219 | Single owner of immutable **Session Genesis**, staged **Runtime Context Deltas**, and `PromptPrefix::Replay` (`ADR-0005`). |

### 1.3 Implementation files (`src/session/`, 23 C++ files, 18,199 LOC)

| File | LOC | Role |
| --- | ---: | --- |
| `SessionCoordinator.cpp` | 4,089 | **Monolith.** Houses `Owned` session-open logic, `McpRuntime` (lines 720–1315), pipeline/observer wiring, `PreparedPrompt` skill/template/media ingestion (lines 1986–2240), `SessionReplaced`/workspace/resource reload orchestration, telemetry publishing, all 34 command handlers, `UserBash` subprocess lifecycle, `SessionCoordinator::Open`, destructor teardown, and `ReadModelSubscription`. |
| `ContextPipeline.cpp` | 2,953 | **Monolith.** Houses error/retry helpers (lines 74–112), `ContextCompiler` + media hydration (lines 114–724), compaction & branch summarization planning/streaming/retry (lines 726–2082), `ObservationMasking` (lines 2084–2644), `ContextCompaction` facade (lines 2655–2712), and `RunCompactionCommit` + `pre_compact` hook runner (lines 2714–2953). |
| `SessionStore.cpp` | 2,417 | **Monolith.** Houses path/search/summary helpers, `JsonlSessionStore` (lines 594–1336), `ConversationHistory` + `BranchSettingsScan` (lines 1338–1837), `SessionDirectory` public free functions (lines 1839–2099), and `ForkSnapshot` implementation (lines 2101–2417). |
| `SessionCodec.cpp` | 2,190 | **Monolith.** Houses `JsonStruct`/`JsonValueCodec` Wire Struct descriptors for v4 (lines 67–609), RNG/ISO timestamps (lines 611–745), envelope/DOM decode (lines 747–865), fast-path summary scanner (lines 922–1077), lazy pre-compaction indexer + `pread` hydrator (lines 1079–1599), full-file streaming parser + JSONL export (lines 1600–2190). |
| `PromptRun.cpp` | 1,619 | `StreamedTurn`, `IsSilentOverflow`/`IsRecoverableLengthStop`, `SessionCoordinator::Impl::PromptRun` coroutine lifecycle (MCP declaration barrier, `user_prompt_submit` hooks, proactive/reactive/silent-overflow compaction, retry countdown loop, steering/follow-up draining, tool batching, `stop` gate, `Shutdown`/`Finish`). |
| `ReadModel.cpp` | 1,070 | `ApplyReadModelPatchInPlace`, usage/cost/cache-TTL telemetry, `ActiveLineageRecords`, `ActiveWindowRecords`, `ComputeSessionStats`, `ComputeContextOccupancy`, `ComputeTurnTelemetry`, `ListForkableUserMessages`, `ListResourceCommands`, and `ReadModelBroker` (outbox + re-entrant subscriber safety). |
| `SessionInternal.hpp` | 810 | Shared private header declaring `SessionHeader`, `StoredRecord`, `DeferredPrefixIndex`, `BranchSettingsScan`, `JsonlSessionStore`, `ConversationHistory`, `ContextCompiler`, `ContextCompaction`, `ReadModelBroker`, and the entire `SessionCoordinator::Impl` class. |
| `PromptPrefix.cpp` | 797 | Structured prompt section diffing, skill catalog diffing, `ToolSelectionDelta` computation/folding, `TurnStage`, and `Replay`. |
| `SessionHtmlExport.cpp` | 770 | Self-contained HTML export writing a Pi-compatible **camelCase** `SessionData` JSON payload into zlib-compressed templates (`export_html/`). |
| `InteractionQueue.cpp` | 367 | Single-open-item FIFO queue for approvals and MCP elicitations with policy re-evaluation and cancellation safety. |
| `SessionSettings.cpp` | 360 | Pure state machine implementing `ADR-0012` settings precedence and `ThinkingRecord()` tracking. |
| `HookStopGate.cpp` / `.hpp` | 151 / 66 | `stop` Lifecycle Hook gating, blocking-reason folding, combined 2,500-token spill budget (`ADR-0013`). |
| `HistoryReplay.cpp` / `.hpp` | 96 / 36 | Cross-model replay sanitizer (`ProducedBy`, `DropModelState`, `PortableToolCallId`, `MissingToolResults`), mirroring Pi's `transformMessages`. |
| `SessionMedia.cpp` / `.hpp` | 91 / 48 | Per-session durable `MediaBlobStore` vs in-memory blob map plus LRU base64 cache capped at `kMaxActiveBase64Bytes`. |
| `PromptSubmitHooks.cpp` / `.hpp` | 67 / 42 | `user_prompt_submit` hook payload writer and outcome folder (`ADR-0013`). |
| `ActiveWindow.cpp` / `.hpp` | 56 / 66 | Single-rule `LocateActiveWindow` template and `ConversationHistory::ResolveActiveWindow` (`ADR-0007`). |
| `SessionHtmlExport.hpp` | 23 | Declaration for `ExportSnapshotToHtmlFile`. |
| `SessionExportHtmlAssets.hpp` | 15 | Extern spans for zlib-compressed HTML/CSS/JS assets generated by `cmake/GenerateSessionExportHtmlAssets.cmake`. |

### 1.4 Embedded HTML Viewer (`src/session/export_html/`, 7 files, 4,524 LOC)

`template.html` (56), `template.css` (1,085), `template.js` (2,055), `vendor/highlight.min.js` (1,213), `vendor/marked.min.js` (79), `vendor/marked-cjk-friendly.min.js` (6), `LICENSE` (30 — MIT attribution to `@earendil-works/pi-coding-agent`). Built via `cmake/GenerateSessionExportHtmlAssets.cmake` (`CMakeLists.txt:219,233`).

---

## 2. Boundary Trade-Offs & Leaks

### 2.1 Why `cli` and `tui` include 6–7 `pike/session/*.hpp` headers — **Trade-off**

Direct includes verified across higher layers:

- **`src/cli/` (7 headers):** `ConversationRecord.hpp`, `Interaction.hpp`, `PromptQueue.hpp`, `ReadModel.hpp`, `RunOutcome.hpp`, `SessionCommand.hpp`, `SessionDirectory.hpp` (plus `include/pike/cli/HostProtocol.hpp` includes `ReadModel.hpp`).
- **`src/tui/` (6 headers):** `ConversationRecord.hpp`, `Interaction.hpp`, `PromptQueue.hpp`, `ReadModel.hpp`, `SessionCommand.hpp`, `SessionDirectory.hpp`.
- **`src/agents/` (3 headers):** `ConversationRecord.hpp`, `ReadModel.hpp`, `SessionCommand.hpp`.
- **`include/pike/frontend/` (3 headers):** `ReadModel.hpp`, `SessionCommand.hpp`, `SessionCoordinator.hpp`.

**Classification:** Pure value contracts vs. runtime engine seams are cleanly separated in practice:
- **Pure value/contract headers:** `ConversationRecord.hpp`, `Interaction.hpp`, `PromptQueue.hpp`, `ReadModel.hpp`, `RunOutcome.hpp`, `SessionCommand.hpp` — neither `cli` nor `tui` nor `agents` includes `SessionCoordinator.hpp` directly; all three go through `SessionChannel` (`frontend`).
- **Out-of-session persistence utility header:** `SessionDirectory.hpp` is included directly by `cli` (4 files) and `tui` (3 files) for session pickers, `--continue`, `--session`, `pike session export/import/delete/rename/search`, and `ForkPersistedSessionSnapshot`.
- **Runtime engine seam:** `SessionCoordinator.hpp` is only included outside `session/` by `frontend` (`SessionChannel.hpp`, `SessionSpec.hpp`), `tests/bench/PikeBench.cpp`, and test helpers.

Re-exporting all 6 value headers through a single umbrella header in `frontend` would only obscure dependencies (`ADR-0014`). The real boundary leak is not header count—it is the three **zero-external-consumer** headers sitting outside `internal/` (Section 2.3) and `SessionDirectory.hpp` mixing filesystem/listing APIs with JSONL v4 wire encoding helpers (Section 5.4).

### 2.2 `SessionChannel` (`frontend`) vs. `SessionCoordinator` (`session`) split — **P1**

`SessionChannel` (`src/frontend/SessionChannel.cpp`, 611 LOC) is intended as the composition root owning `EventLoop`, `HttpClient`, `ModelRuntime`, `OffloadPool`, `ToolPipeline`, and `SessionCoordinator`. In practice, ownership is split awkwardly across three areas:

1. **Duplicate `ResourceLoader` / `HooksConfig` loading (`P1`):**
   - `SessionChannel::OpenInternal` (`src/frontend/SessionChannel.cpp:304`) loads `ResourceLoader` synchronously and passes `initial_resources` into `SessionCoordinator::Open`.
   - `SessionCoordinator::Open` (`src/session/SessionCoordinator.cpp:3923-3930`) validates `--hooks <path>` **again** with no `config_dir` or `project_trusted`, and `BuildInitialReadModel` (`src/session/SessionCoordinator.cpp:299-302`) discards `initial_resources` whenever `opts.no_hooks` or `!opts.hooks_config_path.empty()`, calling `resource_loader->Reload()` a second time on disk.
   - Direct `SessionCoordinator::Open` callers without `config.resources` hit `LoadCoordinatorInitialHooks` (`src/session/SessionCoordinator.cpp:150-171`), which synchronously reads `config.json` and `ProjectTrust` from disk inside `session`.
   - **Zero-debt ideal:** `ResourceLoader` is resolved once in the composition root (`frontend`) or injected behind a single callback/snapshot; `SessionCoordinator` never reads `config.json` or `ProjectTrust` directly for fallback hook diagnostics.
2. **MCP startup barrier split (`Trade-off`):**
   - `SessionCoordinator::Impl::McpRuntime` owns `McpHost` and its lifecycle (`StartInitialMcp`, `WatchMcpStartup`, `reconcile_mcp_servers`), while `SessionChannel::Impl::AwaitInitialMcpIfSync` (`src/frontend/SessionChannel.cpp:166-195`) pumps the reactor for up to **10 minutes** when `!async_mcp_startup`.
   - `PromptRun::AwaitInitialDeclarations` (`src/session/PromptRun.cpp:1132-1158`) separately waits with `declarations_only = true` before freezing **Session Genesis**. That split matches `ADR-0005`, but spreads readiness invariants across `SessionChannel`, `SessionCoordinator::McpRuntime`, and `PromptRun`.
3. **Model selection & settings ownership (`P2`):**
   - `SessionChannel::OpenInternal` (`src/frontend/SessionChannel.cpp:355-395`) resolves the model, selects it in `ModelRuntime::Catalog()`, and copies launch settings into `SessionCoordinator::Config`.
   - `SessionCoordinator` then re-applies `ConfigLoaded`, `HistoryOpened`, and `CatalogUpdated` via `SessionSettings`, while `SessionCoordinator::Impl::SubmitSwitchModel` (`src/session/SessionCoordinator.cpp:2892-2916`) mutates the global `ModelRuntime::Catalog().SelectModel(...)` directly. That's fine for one session per `ModelRuntime`, but conflates session-local selection with catalog state.
4. **Duplicate `no_hooks` / `hooks_config_path` fields (`P2`):**
   - Carried on both `SessionCoordinator::Config` (`include/pike/session/SessionCoordinator.hpp:244-245`) and `ResourceLoaderOptions` (synced via `ApplyHooksToResourceOptions`, `src/session/SessionCoordinator.cpp:140-148`).

### 2.3 Single-layer headers sitting outside `internal/` — **P2**

Checking every `#include "pike/session/*.hpp"` outside `include/pike/session/`, `src/session/`, and `tests/session/`:

| Header | External Consumers | `tests/session/` Consumers | Leak Vector |
| --- | ---: | ---: | --- |
| `ObservationMasking.hpp` | **0** | 1 | Included by `CompactionConfig.hpp:4` solely to embed `ObservationMaskingConfig observation_masking{}`. Free functions `ShouldMaskObservations` / `MaskStaleToolOutputs` and `ObservationMaskingResult` are exposed across every layer that transitively includes `SessionCoordinator.hpp`. |
| `CompactionConfig.hpp` | **0** | 0 | Only included by `SessionCoordinator.hpp:7`, `SessionSettings.hpp:7`, and `SessionInternal.hpp:9`. |
| `SessionSettings.hpp` | **0** | 0 | Only included by `SessionCoordinator.hpp:12`, `SessionInternal.hpp:17`, and `SessionSettings.cpp:1`. |

**Zero-debt ideal:** Move `ObservationMasking.hpp` (`MaskStaleToolOutputs`, `ShouldMaskObservations`, `ObservationMaskingResult`) to `include/pike/session/internal/ObservationMasking.hpp`, and move `ObservationMaskingConfig` (a pure value config struct) into `CompactionConfig.hpp` (or `pike/config/Settings.hpp`). That eliminates the `#include "pike/ai/InferenceRequest.hpp"` pull from `CompactionConfig.hpp` -> `ObservationMasking.hpp` -> `InferenceRequest.hpp` across callers that only need compaction config structs.

### 2.4 Downward & upward layer leaks — **P1**

1. **Vendor/model-name policy hardcoded upward from `ai` (`P1`):**
   - `SessionCoordinator.cpp:1468-1471` (`BeginToolBatch`):
     ```cpp
     if (info.has_value() &&
         (info->provider == "anthropic" || info->id.starts_with("claude"))) {
       max_image_dim = 1568U;
     }
     ```
     Vendor-specific image resize limits belong on `pike::ai::ModelInfo`, not string-matched inside `SessionCoordinator`.
   - `ReadModel.cpp:206-208,216-243` (`ResolvePromptCacheTtlMs`): hardcodes `kShortDefaultMs = 300'000`, `kAnthropicLongMs = 3'600'000`, `kOpenAiLongMs = 86'400'000`, and falls back to Anthropic's 1h TTL for unknown protocols under `CacheRetention::kLong` (`ReadModel.cpp:238`).
2. **Tool error-body text sniffing in `ContextPipeline` (`P1`):**
   - `ContextPipeline.cpp:2208-2218` (`IsToolResultError`) inspects rendered tool-result prose to decide whether an `edit`/`write` succeeded:
     ```cpp
     return text.starts_with("Error[") || text.starts_with("Error:") ||
            text.starts_with("error:") || text.starts_with("Could not find ") ||
            text.starts_with("Found ") || text.starts_with("cannot ");
     ```
     `text.starts_with("Found ")` can false-positive on successful tool outputs starting with `"Found "`. Because `ToolExecutionRecord::success` is dropped when compiling into `pike::ai::ModelMessage`, `ObservationMasking` falls back to prose sniffing.
3. **Host Protocol / CLI wire formatting leaking through `SessionDirectory.hpp` (`Trade-off`):**
   - `SessionDirectory.hpp:163-177` exposes `WriteSessionEntryJson`, `EncodeSessionHeaderJson`, and `EncodeSessionEntryJson`. `WriteSessionEntryJson` is called directly by `src/cli/HostProtocol.cpp:835,1286,1324` so Host Protocol embeds JSONL v4 record syntax directly on the wire.
4. **Tool-name literals duplicated in `ContextPipeline.cpp` (`P2`):**
   - `AddFileOpFromToolArgs` (`ContextPipeline.cpp:891-946`) and `BuildToolCallMetaById` (`ContextPipeline.cpp:2174-2206`) hardcode `"read"`, `"write"`, `"edit"`, `"read_many"`, `"edit_many"`, `"bash"`, and their JSON argument keys (`"path"`, `"paths"`, `"files"`). Tool metadata should live with the built-in tool definitions in `pike/tools`.

No UI (`tui`), daemon, or `HostProtocol` headers are included anywhere inside `session/`. The layer DAG is clean.

---

## 3. Hardcoding & Implicit Conventions

### 3.1 The 2 `ENV_READ_BUDGETS` `getenv` sites in `SessionStore.cpp` — **P2**

`scripts/check_architecture_rules.py:92-107` ratchets `src/session/SessionStore.cpp` at **2**:

1. `src/session/SessionStore.cpp:62` — `store_detail::HasExplicitSessionDirOverride`: calls `std::getenv("PIKE_SESSION_DIR")`.
2. `src/session/SessionStore.cpp:1869` — `ResolveSessionDir`: calls `std::getenv("PIKE_SESSION_DIR")` a second time.

Notably, `DefaultDataDir()` (`SessionStore.cpp:1840`) already delegates cleanly to `pike::config::DefaultDataDir()`, and `ListPersistedSessions` (`SessionStore.cpp:1889`) calls both functions sequentially, reading `PIKE_SESSION_DIR` twice per call. Moving `PIKE_SESSION_DIR` resolution into `pike::config::AgentPaths` (or passing it down from `config`/frontend) drops `src/session/SessionStore.cpp` to **0** in `ENV_READ_BUDGETS`.

### 3.2 Magic constants, timeouts, caps, and path assumptions

| Location | Constant / Hardcode | Severity | Notes |
| --- | --- | --- | --- |
| `src/session/SessionCoordinator.cpp:1470` | `1568U` (`"anthropic"` / `"claude"`) | P1 | Vendor image cap hardcoded in coordinator (see 2.4). |
| `src/session/ReadModel.cpp:206-208` | `300'000` / `3'600'000` / `86'400'000` ms | P2 | Vendor cache TTL defaults hardcoded in `ReadModel.cpp`; `kLong` unknown protocol defaults to Anthropic 1h. |
| `src/session/SessionCoordinator.cpp:3198-3199,3214` | `env_unset = {"PIKE_SESSION_ID", ...}` & `"/bin/sh", "-c"` | P2 | `!` user bash ignores configured `settings.merged.shell_path` (unlike `BashExecutor`). |
| `include/pike/session/SessionCoordinator.hpp:228` | `user_bash_timeout{30000}` ms | P2 | Hardcoded 30s default (distinct from `BashExecutor`'s no-default-timeout per `ADR-0011`). |
| `src/session/SessionCoordinator.cpp:3084` | `kMaxEntries = 24U` | P2 | Unconfigurable workspace snapshot entry cap in `FormatWorkspaceSystemSuffix`. |
| `src/session/SessionCodec.cpp:41-46` | `kMaxHeaderScanBytes = 1 MiB`, `kHeaderReadChunkBytes = 4 KiB`, `kStreamReadChunkBytes = 256 KiB`, `kMinLazyPreCompactionBytes = 1 MiB`, `kMinLazySkippedEntries = 64` | P2 | Reasonable tuning constants, undocumented as contract thresholds. |
| `src/session/SessionCodec.cpp:922-941,969-1004,1119-1166` | Fast-path JSON field sniffing requires `line.size() >= 256` (skip) / `>= 48` (summary), `"type"` first, no whitespace after `:`, and `"id"`/`"parent_id"`/`"timestamp"` within first **320 bytes** | P2 | Safe because DOM fallback exists, but implicitly coupled to `WriteEntryEnvelope`'s exact byte order. |
| `src/session/SessionCodec.cpp:945` | `hops < 128` in `ResolveSkippedParent` | P2 | Silent truncation if >128 consecutive unsupported records exist. |
| `src/session/ContextPipeline.cpp:2094-2096` | `kMaxBashSummaryBytes = 280`, `kMaxBashFirstLineBytes = 100`, `kMaxBashErrorLineBytes = 120` | P2 | Observation masking bash-summary caps hardcoded inline rather than on `ObservationMaskingConfig`. |
| `src/session/ContextPipeline.cpp:1464-1466` | Default fallback context window `128000U`, floor `1024U`, summary min `256U` (`line 1480`) | P2 | Implicit magic budgets when `context_window_tokens == 0`. |
| `src/session/ContextPipeline.cpp:2256-2259` | 8 hardcoded `kErrorMarkers` (`"error:"`, `"FAILED"`, etc.) | P2 | Language-biased bash error line detection. |
| `src/session/HookStopGate.hpp:22` | `kCombinedStopContextLimit = 2500` | P2 | Matches `ADR-0013` default, not configurable. |
| `src/session/HistoryReplay.cpp:58` | `kMaxLength = 64` (`PortableToolCallId`) | Trade-off | Provider-common lowest denominator (OpenAI tool_call_id cap). |
| `src/session/SessionStore.cpp:181,1553` | `100` collision attempts for 8-hex-digit entry IDs | Trade-off | Falls back to full UUIDv7-like session ID on collision. |
| `src/session/SessionStore.cpp:365-366` | Search snippet `16384` byte cap per tool/bash record, window `32`/`64`/`96` chars | P2 | Unconfigurable search indexing truncation. |
| `include/pike/session/CompactionConfig.hpp:18` | `kEstimatedTokensPerImage = 1200` | Trade-off | Intentional fixed estimate per `ADR-0009`/compaction design. |
| `src/session/SessionCoordinator.cpp:2004,2122,2158` | `kMaxPdfAttachmentBytes`, `kMaxAttachmentsPerTurn`, `kMaxTotalImageBytesPerTurn` (imported from `support`) | Trade-off | Properly centralized in `pike::support` (`ImageUtils.hpp`/`MediaBlobStore.hpp`). |

### 3.3 Implicit state-transition assumptions

- **`observation_masking_latched` (`P2`):** Lives as a raw `bool` on `SessionCoordinator::Impl` (`src/session/SessionInternal.hpp:806`), mutated inside `PromptRun::BuildTurnRequest` (`PromptRun.cpp:476-479`), and reset in three separate methods in `SessionCoordinator.cpp`: `PublishRecordsSince` (`line 1667`), `PublishSessionReplaced` (`line 2364`), and `CompleteSwitchBranch` (`line 3403`).
- **`ListForkableUserMessages` (`P2`):** Scans `base.records` (all branches, not `ActiveLineageRecords`), `ReadModel.cpp:957-966`. Undocumented whether cross-branch selection in `/fork` is intentional.
- **`BuildCompactionPlan` must precede the first `co_await` (`P1`):** `RunCompactionCommit` (`ContextPipeline.cpp:2797`) accepts `const ConversationHistory&` across suspension points while `SessionCoordinator::Submit` permits `SetSessionName` / `SetThinkingLevel` / `SetDisabledSkills` / `ReconcileMcpServers` during active compaction (which can call `history.AppendBatch` and reallocate `entries_`). Safe today **only** because `BuildCompactionPlan` runs synchronously before the first `co_await` and `ResolveActiveWindow()` is re-called afterwards (`ContextPipeline.cpp:2924`).
- **Compaction `kInternal` mismatch (`P2`):** `PromptRun::StreamTurnWithRecovery` (`PromptRun.cpp:985-989`) hardcodes `kInternal: "context overflow left no records to summarize"` instead of using `CompactionRunSpec::nothing_to_compact_error` (`ContextPipeline.cpp:2879`).
- **Silent reload error on `cwd` change (`P2`):** `PublishSessionReplaced` (`SessionCoordinator.cpp:2424`) calls `(void)SubmitReloadResources({})`, discarding failures and briefly publishing the new `cwd` with the previous workspace's `resources`.
- **Empty-target fork divergence (`P2`):** `SubmitForkSession` (`SessionCoordinator.cpp:2643-2645`) creates a lazy in-memory `ConversationHistory` when `target_leaf_id` is empty, whereas `ForkSnapshot` (`SessionStore.cpp:2249-2315`) eagerly writes an empty `.jsonl` file with `O_CREAT|O_EXCL`.

---

## 4. Dirty Code, Monolith Split Seams & Lifetime Hazards

### 4.1 Monolith split seams

#### A. `SessionCoordinator.cpp` (4,089 / 4,100 LOC — 11 lines headroom) — **P1**

Conflates at least 6 distinct modules in one file:
1. **`McpRuntime`** (`lines 720–1315`, ~595 LOC) — MCP lifecycle, startup waiters, reload/reconnect/reconcile slots. Clean seam -> `src/session/McpRuntime.cpp` + `.hpp`.
2. **Prompt Submission Preparation** (`lines 1986–2240`, ~255 LOC) — attachment loading, magic-byte/modality gating, skill/template expansion (`PreparedPrompt`). Clean seam -> `src/session/PromptPreparation.cpp`.
3. **Session Lifecycle Commands** (`lines 2355–2760`, ~405 LOC) — `PublishSessionReplaced`, `EnsureFullHistoryLoaded`, `InjectHistory`, `New`/`Resume`/`Fork`/`Clone`/`Import`/`Export`. Clean seam -> `src/session/SessionLifecycle.cpp`.
4. **Command Admission & Slash Parsing** (`lines 480–515, 2765–2885`, ~155 LOC) — `AdmissionFor`, `ParseSlashCommandArgs`, `ParseHeadlessTrustAction`.
5. **Resource / Hook / Telemetry Projection** (`lines 140–277, 1690–1985, 2245–2354`, ~540 LOC) — `ProjectResources`, `SyncHooksToPipeline`, `PublishSettings`, `PublishTurnTelemetryIfChanged`.
6. **`SessionCoordinator::Open` + teardown + `ReadModelSubscription`** (`lines 3914–4089`).

#### B. `ContextPipeline.cpp` (2,953 / 3,000 LOC — 47 lines headroom) — **P1**

Conflates 4 independent subsystems with minimal shared state:
1. **`ContextCompiler` + media hydration** (`lines 114–724`, ~610 LOC) -> `src/session/ContextCompiler.cpp`.
2. **Compaction & Branch Summarization + `RunCompactionCommit` + `pre_compact` hooks** (`lines 726–2082, 2655–2953`, ~1,655 LOC) -> `src/session/ContextCompaction.cpp`.
3. **`ObservationMasking`** (`lines 2084–2644`, ~560 LOC) -> `src/session/ObservationMasking.cpp` (pairs naturally with moving `ObservationMasking.hpp` to `internal/`).
4. **Recovery helpers** (`lines 74–112`: `NormalizeRecoveryConfig`, `IsTransientError`, `ComputeRetryDelay`) -> `src/session/RecoveryPolicy.cpp` or `PromptRun.cpp`.

#### C. `SessionStore.cpp` (2,417 / 2,500 LOC — 83 lines headroom) — **P1**

Conflates 4 cohesive pieces:
1. **`JsonlSessionStore`** (`lines 594–1336`, ~742 LOC) -> `src/session/JsonlSessionStore.cpp`.
2. **`ConversationHistory` + `BranchSettingsScan`** (`lines 1338–1837`, ~500 LOC) -> `src/session/ConversationHistory.cpp`.
3. **`SessionDirectory` free functions + search** (`lines 1839–2099`, plus search helpers `lines 350–592`) -> `src/session/SessionDirectory.cpp`.
4. **Snapshot forking** (`lines 2101–2417`, ~316 LOC) — also **duplicates** `JsonlSessionStore::CreateBranchedSession` (Section 4.2).

#### D. `SessionCodec.cpp` (2,190 / 2,200 LOC — 10 lines headroom) — **P1**

Conflates 3 distinct concerns:
1. **Wire Struct codec definitions (`JsonStruct`/`JsonValueCodec`)** (`lines 67–609`, ~543 LOC) -> `src/session/SessionWireCodec.cpp`.
2. **Fast-path scanner & lazy pre-compaction indexer** (`lines 922–1599`, ~678 LOC) -> `src/session/SessionLazyIndex.cpp`.
3. **Full JSONL streaming reader, header reader, deferred hydrator, exporter** (`lines 1600–2190`, ~590 LOC).

### 4.2 Concrete code duplication & copy-paste bugs

| Severity | Finding | Primary Source |
| --- | --- | --- |
| **P1** | **Double `owned_store.emplace` in `SessionCoordinator::Open` (`kInMemory`):** literally constructs and overwrites `owned->owned_store` twice in a row. | `src/session/SessionCoordinator.cpp:3934-3938` |
| **P2** | **Duplicate `if (!weak.Alive()) return Ok();` guard** in `SubmitCloneSession`. | `src/session/SessionCoordinator.cpp:2681-2686` |
| **P1** | **Duplicated compaction-boundary label-remapping & label-appending fork algorithm** between `JsonlSessionStore::CreateBranchedSession` and `BuildForkedLineageRecords`. | `src/session/SessionStore.cpp:1043-1126` vs `src/session/SessionStore.cpp:2162-2235` |
| **P1** | **Three separate POSIX `::read` + `std::memchr('\n')` JSONL line-framing loops** in `SessionCodec.cpp`. | `ScanLazyIndexFromFd` (`1234`), `ParseSnapshotFromJsonlFile` (`1901`), `ReadSessionSummaryFromJsonlFile` (`2003`) |
| **P2** | **Three separate parent-pointer lineage walkers** in `SessionStore.cpp` instead of one helper. | `ActiveLineageRecords` (`293`), `ConversationHistory::BranchLineage` (`1696`), `BuildLineageFromIndex` (`2105`) |
| **P2** | **Duplicated `NormalizePath` / `NormalizeLexicalPath`** across `SessionStore.cpp` and `ContextPipeline.cpp`. | `SessionStore.cpp:477` vs `ContextPipeline.cpp:2125` |
| **P2** | **Parallel `UpdateSummaryForRecord` logic** in `SessionStore.cpp` vs `ProcessSummaryLine` / `ParseJsonlLines` in `SessionCodec.cpp`. | `SessionStore.cpp:235` vs `SessionCodec.cpp:1006,1660` |
| **P2** | **Duplicate `Open` hook validation & double `Reload()`** (see Section 2.2). | `SessionCoordinator.cpp:3923-3930, 299-302` |
| **P2** | **Duplicate `AccumulateStatsUsage` / `AccumulateBilledUsage`** share most fields in `ReadModel.cpp`. | `ReadModel.cpp:150-198` |

### 4.3 Re-entrancy & lifetime audit

Pike's `LifetimeOwner` / `WeakHandle` + `EventLoop::ReleaseAfterFrames` design is generally disciplined:
- `ReadModelBroker` (`src/session/ReadModel.cpp:976-1065`) uses an outbox + `notifying_` flag + deferred subscriber erasure + `lifetime_.Weak()` on every callback — safe against re-entrant `Publish()`, `Subscribe()`, `Unsubscribe()`, and destructor calls.
- `InteractionQueue` (`src/session/InteractionQueue.cpp:114-160, 240-360`) checks `weak.Alive()` after every `hooks_.publish` and callback invocation, preventing use-after-destroy.
- `SessionCoordinator::~SessionCoordinator` (`src/session/SessionCoordinator.cpp:3966-3996`) invalidates lifetimes, cancels slots, clears pipeline hooks/observers, and defers freeing `impl_` (including `file_lock_`) via `loop.ReleaseAfterFrames(...)`.

**Remaining lifetime fragility:**
- `SubmitCompact` (`SessionCoordinator.cpp:3144`), `SubmitSwitchBranch` (`SessionCoordinator.cpp:3494`), and `SubmitReloadResources` (`SessionCoordinator.cpp:3592`) capture raw `this` (`Impl*`) in `ActiveTaskSlot::Start` task factories (unlike `PromptRun`, which holds `pike::WeakHandle<Host>`). Safety depends strictly on `~SessionCoordinator` cancelling all three slots before teardown.
- `SessionCoordinator::Impl::MakeInteractionHooks` (`SessionCoordinator.cpp:2999-3005`) captures raw `this` in `publish`, `active_turn_id`, and `interrupt_run` lambdas (safe today because `interactions` is a direct member of `Impl` and `interactions.Close()` runs in `~SessionCoordinator` before `impl_` is freed).
- `SessionCoordinator::Impl::PublishRecordsSince` (`SessionCoordinator.cpp:1635-1689`) calls `PublishTurnTelemetryIfChanged` after checking `weak.Alive()` inside the loop; `SubmitSwitchBranch` -> `CompleteSwitchBranch` checks `weak.Alive()` consistently, though `CommitRecord` inside `CompleteSwitchBranch:3417` is not followed by anything dereferencing `this` (good).
- `SessionCoordinator::Impl::Submit` handlers for `AppendBranchSummary` / `SetSessionName` / `SetEntryLabel` / `CloseSession` correctly avoid post-publish member access.

---

## 5. Dead Code & Architectural Decay Risks

### 5.1 Obsolete Pi-era, `ADR-0011` Background Job, and pre-`ADR-0009` remnants

| Severity | Finding | Primary Source |
| --- | --- | --- |
| **P2** | **Stale `ADR-0011` Background Job comment:** `RuntimeContextDeltaRecord::details_json` comment still says `// (e.g. BashDetailsWire for background job completions).` even though `ADR-0011` removed Background Jobs entirely. | `include/pike/session/ConversationRecord.hpp:78-79` |
| **P2** | **Pre-`ADR-0009` / Pi-era `content_blocks` field on `UserPromptRecord`:** comment says `// Legacy inline content blocks (preserved for decoding pre-ADR-0009 JSONL sessions`, contradicting `ADR-0007`/`ADR-0009`'s zero-legacy-debt stance (and `kCurrentSessionVersion = 4` rejects all non-v4 files). | `include/pike/session/ConversationRecord.hpp:111-113` |
| **P2** | **Unused-in-production `CustomMessageRecord`:** comment says `// Extension-injected message preserved from Pi session files.` Zero production constructors exist anywhere in `src/` (only decoder/renderer/test support). | `include/pike/session/ConversationRecord.hpp:167-178` |
| **P2** | **CamelCase `readFiles` / `modifiedFiles` fallback keys** still decoded alongside snake_case `read_files` / `modified_files` in `MergeFileOpsFromDetailsJson`, contradicting `ADR-0007`'s clean snake_case v4 format. | `src/session/ContextPipeline.cpp:968-971` |
| **P2** | **Stale Pi `transformMessages` comment** (harmless informational reference, explains intent). | `src/session/HistoryReplay.hpp:15` |

### 5.2 Parallel camelCase serializer in `SessionHtmlExport.cpp` — **P1**

`src/session/SessionHtmlExport.cpp` (770 LOC) maintains a **completely separate hand-written camelCase Pi-compatible JSON serializer** (`WriteRecordPayload`, `SerializeSessionData`, `lines 535–680`) emitting `"role":"toolResult"`, `"toolCallId"`, `"firstKeptEntryId"`, `"fullOutputPath"`, `"cacheRead"`, `"cacheWrite"`, `"totalTokens"`, `"stopReason"`, `"errorMessage"`, `"thinkingLevel"`, `"modelId"`, `"parentSession"`, `"leafId"`, and `"systemPrompt":""`.

- **Decay risk:** Every new `ConversationRecord` variant or field must be manually mirrored in **three** places: `SessionCodec.cpp` Wire Structs, `HostProtocol.cpp` projections, and `SessionHtmlExport.cpp`.
- Already **silently drops payloads** for `branch_head`, `codemode_store`, `session_info`, and `context_handoff` by writing bare `{"type": "<kind>"}` stubs (`SessionHtmlExport.cpp:624-628`).
- `src/session/export_html/` (4,524 LOC vendored from `@earendil-works/pi-coding-agent`) locks `SessionHtmlExport.cpp` into this Pi schema until the viewer template is updated or replaced.

### 5.3 Test-only public API surface in `SessionDirectory.hpp` — **P2**

- `EncodeSessionHeaderJson` (`SessionDirectory.hpp:170`) and `EncodeSessionEntryJson` (`SessionDirectory.hpp:175`) have **zero production callers** (used only by unit/E2E tests in `tests/`).
- `WriteSessionEntryJson` (`SessionDirectory.hpp:163`) is used in production only by `src/cli/HostProtocol.cpp:835,1286,1324` (and `SessionCodec.cpp:1736`).

### 5.4 Growth trajectory (last 200 commits: `e81933a6` -> `f00e9d0e`)

| File | 200 commits ago | HEAD | Delta | Budget | Headroom |
| --- | ---: | ---: | ---: | ---: | ---: |
| `src/session/ContextPipeline.cpp` | 2,074 | 2,953 | **+879** | 3,000 | 47 |
| `src/session/PromptRun.cpp` | 1,477 | 1,619 | **+142** | 2,000 | 381 |
| `src/session/SessionStore.cpp` | 2,387 | 2,417 | **+30** | 2,500 | 83 |
| `src/session/SessionCodec.cpp` | 2,193 | 2,190 | -3 | 2,200 | 10 |
| `src/session/SessionCoordinator.cpp` | 4,097 | 4,089 | -8 | 4,100 | 11 |
| `src/session/ReadModel.cpp` | 1,109 | 1,070 | -39 | 2,000 | 930 |

Over the last 100 commits touching `session/`, 27 files changed (+3,569 / -1,897 lines). `ContextPipeline.cpp` is the fastest-growing hotspot (+879 lines in 200 commits, largely from Observation Masking and `pre_compact` hooks) and will hit its 3,000-line ceiling on the next medium feature; `SessionCoordinator.cpp` (11 lines headroom) and `SessionCodec.cpp` (10 lines headroom) are effectively frozen until split.

---

## 6. Current Reality vs. Zero-Debt Ideal Architecture

| Dimension | Current Reality | Zero-Debt Ideal |
| --- | --- | --- |
| **Module sizing** | 4 files at 2,190–4,089 LOC (10–83 lines headroom under ratchets). | Every `.cpp` under 1,000 LOC via clean splits (`McpRuntime`, `PromptPreparation`, `SessionLifecycle`, `ContextCompiler`, `ContextCompaction`, `ObservationMasking`, `JsonlSessionStore`, `ConversationHistory`, `SessionDirectory`, `SessionWireCodec`, `SessionLazyIndex`). |
| **Public header surface** | 11 headers in `include/pike/session/`, 3 with 0 external consumers (`ObservationMasking.hpp`, `CompactionConfig.hpp`, `SessionSettings.hpp`). | Free functions/results for `ObservationMasking` live under `internal/`; `CompactionConfig` carries only value config (no `InferenceRequest.hpp` include drag); `SessionDirectory.hpp` stops exporting test-only encoders. |
| **Env & vendor isolation** | 2 `getenv("PIKE_SESSION_DIR")` sites in `SessionStore.cpp`; Anthropic `1568U` in `SessionCoordinator.cpp:1470`; vendor TTL constants in `ReadModel.cpp:206-208`. | `0` `ENV_READ_BUDGETS` entries in `session`; `max_image_dimension` and prompt-cache TTL defaults owned by `pike::ai::ModelInfo` / provider catalog; `!` user bash reuses `settings.merged.shell_path`. |
| **Open-time resource loading** | `SessionChannel` loads `ResourceLoader`, `SessionCoordinator::Open` re-validates `--hooks`, `BuildInitialReadModel` discards and reloads `initial_resources` on hook flags. | Single resource snapshot load in `frontend`, passed cleanly to `SessionCoordinator` (zero duplicate disk reads, zero double `owned_store.emplace`). |
| **Codec & HTML export** | Snake_case v4 Wire Structs in `SessionCodec.cpp` + separate hand-written camelCase serializer in `SessionHtmlExport.cpp` dropping 4 record types + `readFiles`/`modifiedFiles` camelCase remnants. | One canonical v4 schema; HTML viewer consumes v4 JSON directly (or derives from `JsonStruct` metadata with explicit coverage of all 17 `ConversationRecord` types). |
| **Observation masking** | Uses prose-prefix heuristic `IsToolResultError` (`text.starts_with("Found ")`) and stray `observation_masking_latched` bool across 4 sites. | Propagates structured `is_error` on `ModelMessage` (or indexes directly from `ActiveWindow`); masking latch lives inside `PromptRun`/compaction state or `ContextCompiler`. |
| **Lineage & fork reuse** | Duplicated `CreateBranchedSession` vs `BuildForkedLineageRecords`, 3 lineage walkers, 3 POSIX line-framing loops. | Single shared `ForkLineage` builder, single `WalkParentLineage` helper, single `JsonlLineReader`. |
| **Stale remnants** | Background Job comment (`ConversationRecord.hpp:79`), pre-`ADR-0009` `content_blocks`, Pi-era `CustomMessageRecord`, duplicate `weak.Alive()` guard. | Clean `v4` comments and records matching `ADR-0007`/`ADR-0009`/`ADR-0011`. |

---

## 7. Prioritized Action Summary

1. **P1 — Quick defects & cleanliness:**
   - Remove duplicate `owned->owned_store.emplace(...)` (`SessionCoordinator.cpp:3934`) and duplicate `weak.Alive()` (`SessionCoordinator.cpp:2684`).
   - Stop `BuildInitialReadModel` from discarding/reloading `initial_resources` when `no_hooks`/`hooks_config_path` is set (`SessionCoordinator.cpp:299-302, 3923-3930`).
   - Replace `IsToolResultError` prose sniffing (`ContextPipeline.cpp:2208-2218`) with structured `is_error` metadata.
   - Move Anthropic `1568U` (`SessionCoordinator.cpp:1470`) and cache TTL defaults (`ReadModel.cpp:206-208`) to `pike::ai::ModelInfo`.
2. **P1 — Split the 4 ratchet-pinned monoliths & deduplicate:**
   - Split `ContextPipeline.cpp` first (fastest growth: +879 LOC / 200 commits), then `SessionCoordinator.cpp` (11 lines headroom), `SessionCodec.cpp` (10 lines headroom), and `SessionStore.cpp` (83 lines headroom).
   - Unify `CreateBranchedSession` / `BuildForkedLineageRecords` and the 3 POSIX line-framing loops in `SessionCodec.cpp`.
3. **P1 — Retire parallel camelCase HTML export schema:**
   - Decide whether to migrate `export_html/template.js` to JSONL v4 or explicitly document/test coverage gaps for `context_handoff`, `codemode_store`, `session_info`, and `branch_head`.
4. **P2 — Hygiene & ratchets:**
   - Move `PIKE_SESSION_DIR` reads out of `SessionStore.cpp:62,1869` into `pike::config::AgentPaths` (retiring `SessionStore.cpp` from `ENV_READ_BUDGETS`).
   - Move `ObservationMasking` free functions/result to `include/pike/session/internal/` and break `CompactionConfig.hpp` -> `ObservationMasking.hpp` -> `InferenceRequest.hpp` transitive pull.
   - Remove stale `ADR-0011` background-job comment (`ConversationRecord.hpp:79`), `readFiles`/`modifiedFiles` camelCase fallbacks (`ContextPipeline.cpp:969,971`), and confirm whether `UserPromptRecord::content_blocks` / `CustomMessageRecord` can be removed under v4.
   - Route `/compact`, `/reload`, `/trust` interception in `SubmitPromptRun` through the declarative command registry and reuse `settings.merged.shell_path` for `!` user bash.
