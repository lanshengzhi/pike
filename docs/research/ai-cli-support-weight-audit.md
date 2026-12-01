# AI, CLI, and Support Codebase Weight & Cut-Lever Audit

- **Ticket:** `lanshengzhi/pike#58` (Parent map: `#54`; Downstream decision: `#63`)
- **Snapshot audited:** Commit `7464c51` (`src/` + `include/` = **100,222 LOC** across 263 files)
- **Audited scope:** `include/pike/ai/` + `src/ai/`, `include/pike/cli/` + `src/cli/`, and `include/pike/support/` + `src/support/` (**22,739 LOC** across **81 files**, **22.69%** of total production C++)
- **Hard red lines preserved:** Linux C++23, `-fno-exceptions -fno-rtti`, single-threaded `epoll` `EventLoop` + `Offload Pool` (ADR-0001), `ProcDriver` subprocess architecture, and ADR-0011 offline public-seam testing (`Mock Adapter` + `LoopbackHttpServer`).

---

## 1. Executive Summary

| Layer | Headers (files / LOC) | Sources (files / LOC) | Total (files / LOC) | Share of Prod | Realistic Aggressive Cut | Remaining Target |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **`pike_ai`** | 16 / 1,746 | 12 / 6,746 | **28 / 8,492** | 8.47% | ~4,600–4,900 LOC (~56%) | ~3,600–3,900 LOC |
| **`pike_cli`** | 7 / 317 | 10 / 6,347 | **17 / 6,664** | 6.65% | ~5,000–5,500 LOC (~79%) | ~1,150–1,650 LOC |
| **`pike_support`** | 20 / 2,626 | 16 / 4,957 | **36 / 7,583** | 7.57% | ~1,300–1,600 LOC (~19%) | ~6,000–6,300 LOC |
| **Audited Subtotal** | **43 / 4,689** | **38 / 18,050** | **81 / 22,739** | **22.69%** | **~10,900–11,400 LOC (~49%)** | **~11,300–11,800 LOC** |
| *Cross-layer ADR-0008 ripple*¹ | — | — | *~3,078 LOC* | *3.07%* | *~3,078 LOC* | *0 LOC* |

¹ *Not counted in the 22,739 LOC audited subtotal; tracked here for coordination with `#57`, `#59`, `#62`, and `#63`: `ProviderManager.{hpp,cpp}` (1,214 LOC), `ProviderConfigBridge.{hpp,cpp}` (112 LOC), `ProviderCredentialStore.{hpp,cpp}` (284 LOC), `src/tui/TuiProviders.cpp` (436 LOC), and `src/tui/ProviderOverlay.cpp` (1,032 LOC). Also note `src/app/main.cpp` (162 LOC) sits outside `src/cli/` as the thin process entry point.*

**Key findings:**
1. **ADR-0008 (`Model Catalog` + `Provider Preset` + `Provider Credential Store` + provider onboarding) is the single largest avoidable weight center:** **5,403 LOC** inside `ai` + `cli` (`ModelCatalog`, `CatalogParser`, `ModelRouter`, `ModelResolver`, `ModelInfo`/`ProviderTypes`, `ProviderCommand`, `ListModelsCommand`), plus **~105 LOC** in `support/FileUtils.cpp` (`ReadSecureRegularFile`/`VerifySecureRegularFile`, whose sole caller is `ProviderCredentialStore.cpp`), plus **3,078 LOC** across `frontend`/`config`/`tui` — **~8,586 LOC repo-wide** (~8.6% of Pike).
2. **`pike_cli` is 80%+ management commands and secondary wire protocols:** `RpcMode` + `JsonEventStream` + `ReactorLineWriter` consume **2,327 LOC** (34.9% of `cli`); `ProviderCommand` + `ListModelsCommand` consume **1,565 LOC** (23.5%); `McpCommand` consumes **926 LOC** (13.9%, cross-referenced with `#56`); `SessionCliCommand` + its `CliApp` subcommand parser consume **305 LOC**. Core print mode (`PrintMode` without `--mode json`) is only **~400 LOC**.
3. **`pike_ai`'s actual 4-provider streaming inference core is lean (~2.3k LOC), surrounded by ~6.2k LOC of catalog/resolver/alias/mock scaffolding:** `ProviderAdapters.cpp` implements all four wire protocols in 1,616 LOC, whereas `OpenAiStreamDecoder.{hpp,cpp}` alone is **761 LOC** due to OpenRouter `reasoning_details` merging and 25+ legacy camelCase/snake_case usage/cost aliases, and four nearly identical public adapter headers add 216 LOC of Pimpl boilerplate.
4. **`pike_support` is the ADR-0001 runtime floor (7,583 LOC), with ~1.3k–1.6k LOC of clean, red-line-safe cuts:** `EventLoop` (601 LOC) and `OffloadPool` (501 LOC) are already tight. The main cuts in `support` are removing `PIKE_TRACE` fixture recording + merging private `CurlDriver` into `HttpClient` (~320 LOC), removing `ProcDriver`'s `stdin_pipe`/`WriteStdin` machinery if MCP is removed (~230 LOC, sole caller `McpStdioClient.cpp`), deleting `Sha256.{hpp,cpp}` if MCP OAuth is removed (139 LOC, sole callers `McpOAuth.cpp`/`McpToolSource.cpp` — or replacing with OpenSSL `libcrypto`, already linked via `CURL::libcurl`), deduplicating `ProcDriver` cleanup + `OwnedPipe` (~125 LOC), trimming unused `Task::WhenAllTupleAwaiter` + `Task<void>` duplication (~150 LOC), and compacting `Result.{hpp,cpp}` (~175 LOC).
5. **Conservative library stance pays off:** Outside OpenSSL `libcrypto` (already dynamically linked via `libcurl.so`) for SHA-256 and glibc `<fnmatch.h>` for glob matching, **no new third-party library produces meaningful net simplification** in `ai`, `cli`, or `support` (`CliApp`'s parser engine is only ~140 LOC; `ImageUtils` header parsing is ~230 LOC vs ~8k LOC for `stb_image` which violates ADR-0009's zero-codec gate; `Utf8` is 285 LOC).

---

## 2. Exact File-by-File LOC Inventory

### 2.1 `pike_ai` — 28 files, 8,492 LOC (`include/pike/ai/`: 1,746 LOC; `src/ai/`: 6,746 LOC)

| File | LOC | Primary Symbols & Role | Classification |
| :--- | ---: | :--- | :--- |
| `include/pike/ai/AnthropicAdapter.hpp` | 54 | `AnthropicAdapter` Pimpl wrapper + `Config` | Boilerplate (merge/internalize) |
| `include/pike/ai/GeminiAdapter.hpp` | 55 | `GeminiAdapter` Pimpl wrapper + `Config` | Boilerplate (merge/internalize) |
| `include/pike/ai/OpenAiCompatAdapter.hpp` | 53 | `OpenAiCompatAdapter` Pimpl wrapper + `Config` | Boilerplate (merge/internalize) |
| `include/pike/ai/OpenAiResponsesAdapter.hpp` | 54 | `OpenAiResponsesAdapter` Pimpl wrapper + `Config` | Boilerplate (merge/internalize) |
| `include/pike/ai/InferenceRequest.hpp` | 96 | `CacheRetention`, `CachePlan`, `SamplingParameters`, `ToolSchema`, `InferenceRequest` | Core contract |
| `include/pike/ai/ModelMessage.hpp` | 71 | `MessageRole`, `TextBlock`, `ImageBlock`, `ThinkingBlock`, `ToolUseBlock`, `ModelMessage` | Core contract |
| `include/pike/ai/StreamEvent.hpp` | 107 | `TextDelta`, `TextSignature`, `ReasoningDelta`, `ThinkingSignature`, `TokenCost`, `TokenUsage`, `FinishReason`, `ToolCallDelta`, `ToolCall`, `StreamFinished`, `StreamEvent` | Core contract |
| `include/pike/ai/Thinking.hpp` | 157 | `ThinkingLevel`, `ParseThinkingLevel`, `ThinkingLevelsUpTo`, `ClampThinkingLevel`, duplicate `ai_detail::EqualsIgnoreCase` | Core (minor dedup) |
| `include/pike/ai/ProviderAdapter.hpp` | 242 | `ProviderAdapter` base + `detail::StreamAwaiter` coroutine bridge | Core contract (trim catalog virtuals) |
| `include/pike/ai/SseParser.hpp` | 78 | `SseParser` incremental bounded SSE framer | Core runtime |
| `include/pike/ai/MockAdapter.hpp` | 84 | `MockTurn`, `MockScript`, `MockScriptFromEnv`, `MockAdapter` | ADR-0011 test seam |
| `include/pike/ai/ModelInfo.hpp` | 204 | `ModelKind` (mostly dead), `InputModality`, `ModelPricing`, `PromptCacheMetadata` (dead), `MetadataProvenance`, `ModelInfo` | ADR-0008 / trimmable |
| `include/pike/ai/ProviderTypes.hpp` | 74 | `ProviderProtocol`, `ProviderRouteConfig`, `ProviderAuthSource`, `ProviderAuthResolution`, `IsLoopbackUrl`, `HasExplicitAuthHeader`, `ResolveProviderAuth` | Core routing + ADR-0008 auth |
| `include/pike/ai/ModelCatalog.hpp` | 250 | `ProviderPreset`, `DeclaredModelEntry`, `ProviderStatus`, `CacheLoadReport`, `CatalogRefreshOptions`, `CatalogRefreshReport`, `ModelCatalog` | **ADR-0008 cut lever** |
| `include/pike/ai/ModelRouter.hpp` | 98 | `ModelRouter` multi-provider router + catalog pass-throughs | Core router + ADR-0008 glue |
| `include/pike/ai/ModelResolver.hpp` | 69 | `ScopedModel`, `CliModelResolution`, `ModelScopeResolution`, `ResolveCliModel`, `ResolveModelScope`, `FuzzyFilterModels`, `FormatTokenCount` | **ADR-0008 / UX cut lever** |
| `src/ai/ProviderAdapters.cpp` | 1,616 | `StreamDecoderBase`, `AnthropicAdapter`, `OpenAiResponsesAdapter`, `GeminiAdapter`, `OpenAiCompatAdapter` encoders & SSE decoders | Core inference (keep & tighten) |
| `src/ai/OpenAiStreamDecoder.hpp` | 65 | `OpenAiStreamDecoder` class + `PendingToolCall` + `PendingReasoningDetail` | **Rewrite/trim lever** |
| `src/ai/OpenAiStreamDecoder.cpp` | 696 | `openai_stream_wire::*`, OpenRouter `reasoning_details` merge, 25+ usage/cost aliases, tool call reassembly | **Rewrite/trim lever** |
| `src/ai/AdapterCommon.hpp` | 99 | `BuildEndpointUrl`, `StripProviderPrefix`, `ParseRetryAfterMs`, `ClassifyProviderError`, `ApplyPricingFallback`, `ActiveHttpStreams` | Core shared helper |
| `src/ai/AdapterCommon.cpp` | 424 | Error envelope JSON parser, HTTP/stream error classification, pricing fallback, `ActiveHttpStreams::StartSseStream` | Core shared helper |
| `src/ai/SseParser.cpp` | 156 | `SseParser::Feed`, `Complete`, `DispatchLine`, `EmitEvent` | Core runtime |
| `src/ai/MockAdapter.cpp` | 547 | `mock_capture::*` request writer (~170 LOC), `PIKE_MOCK_MODELS` parser (~100 LOC), `MockScriptFromEnv`, `MockAdapter` | ADR-0011 seam (trimmable) |
| `src/ai/ModelCatalog.cpp` | 1,235 | `model_catalog_cache_wire::*`, `InferFamilyHeuristics`, `ResolveModelFromTiers`, disk cache load/save, ETag `304`/TTL parallel refresh | **ADR-0008 cut lever** |
| `src/ai/CatalogParser.hpp` | 52 | `ParsedCatalogEntry`, `ResolveModelsEndpointUrl`, `ParseRemoteCatalogPayload`, `BuildCatalogRefreshRequest` | **ADR-0008 cut lever** |
| `src/ai/CatalogParser.cpp` | 491 | Multi-vendor `/models` JSON schema adapter (`data[]`/`models[]`/`top_provider`/`architecture`/`pricing`) | **ADR-0008 cut lever** |
| `src/ai/ModelRouter.cpp` | 777 | `IsLoopbackUrl`, `ResolveProviderAuth`, `ResolveRouteExplicit`, `BuildAdapter`, `ModelRouter` forwarding | Core router + ADR-0008 cut lever |
| `src/ai/ModelResolver.cpp` | 588 | `SplitThinkingSuffix`, `IsDatedModelId`, `BestFuzzyMatch`, self-rolled `GlobMatchImpl`, `ResolveCliModel`, `ResolveModelScope`, `FuzzyFilterModels` | **ADR-0008 / UX cut lever** |

### 2.2 `pike_cli` — 17 files, 6,664 LOC (`include/pike/cli/`: 317 LOC; `src/cli/`: 6,347 LOC)

*(Note: `src/app/main.cpp` is an additional 162 LOC outside `src/cli/` that dispatches `CliPlan::action` to CLI subcommands and `pike::tui::RunTui`.)*

| File | LOC | Primary Symbols & Role | Classification |
| :--- | ---: | :--- | :--- |
| `include/pike/cli/CliApp.hpp` | 94 | `CliAction`, `CliEnvironment`, `CliPlan`, `ParsePikeCli`, `FormatPikeHelp`, `FormatPikeVersion` | Core CLI (trim surface) |
| `include/pike/cli/PrintMode.hpp` | 52 | `PrintOutputMode`, `BuiltPrompts`, `PrintOptions`, `ReadPipedStdin`, `BuildPrintInput`, `RunPrintMode` | Core headless mode |
| `include/pike/cli/RpcMode.hpp` | 58 | `RpcOptions`, `RpcSessionHost`, `RunRpcMode` | **Primary cut lever** |
| `include/pike/cli/ProviderCommand.hpp` | 24 | `ProviderCommandOptions`, `RunProviderCommand` | **ADR-0008 cut lever** |
| `include/pike/cli/ListModelsCommand.hpp` | 37 | `ListModelsOptions`, `RunListModels` | **ADR-0008 cut lever** |
| `include/pike/cli/McpCommand.hpp` | 17 | `RunMcpCommand` | **MCP cut lever (xref `#56`)** |
| `include/pike/cli/SessionCliCommand.hpp` | 35 | `SessionSubcommand`, `SessionCliPlan`, `FormatSessionCliHelp`, `RunSessionCliCommand` | **Management CLI cut lever** |
| `src/cli/CliApp.cpp` | 1,056 | Self-rolled flag/option parser (~140 LOC), ~38 flags/options, `ParseSessionSubcommand` (133 LOC), conflict validation, mode routing | Core CLI (**heavy trim lever**) |
| `src/cli/PrintMode.cpp` | 424 | `ReadPipedStdin`, `BuildPrintInput` (incl. `@file` text/image), `RunPrintOverChannel` (text + `--mode json`) | Core headless mode |
| `src/cli/HeadlessRuntime.hpp` | 203 | `WriteStderrLine`, `IgnoreSigpipe`, `ReactorLineWriter` (~155 LOC non-blocking `EPOLLOUT` stdout), `OpenHeadlessRuntime` | JSON/RPC I/O glue (**trimmable if JSON/RPC cut**) |
| `src/cli/JsonEventStream.hpp` | 62 | `JsonEventEmitter`, `EncodeWireModelJson`, `EncodeWireUsageJson`, `EncodeWireSessionStatsJson`, `EncodeWireSessionTreeJson`, `EncodeWireCompactionResultJson` | **Primary cut lever** |
| `src/cli/JsonEventStream.cpp` | 792 | CamelCase `pi`-compatible JSONL event projection (`ev_wire::*`, `JsonEventEmitter::State`) and RPC data encoders | **Primary cut lever** |
| `src/cli/RpcMode.cpp` | 1,260 | `rpc_wire::RequestWire`, `RpcSessionHost::Impl` (34 JSONL RPC commands), non-blocking stdin/stdout `EventLoop` runner `RunRpcOverChannel` | **Primary cut lever** |
| `src/cli/ProviderCommand.cpp` | 1,258 | `pike provider {list,add,login,logout,remove,test}` + `--json` + `ScopedEchoOff` interactive TTY onboarding wizard (~350 LOC) | **ADR-0008 cut lever** |
| `src/cli/ListModelsCommand.cpp` | 246 | `pike --list-models [search] [--offline] [--refresh] [--all]` table renderer | **ADR-0008 cut lever** |
| `src/cli/McpCommand.cpp` | 909 | `pike mcp {list,add,remove,login,logout}` + `--json` + OAuth/HTTP/stdio flag parsing (**cross-ref `#56`**) | **MCP cut lever (xref `#56`)** |
| `src/cli/SessionCliCommand.cpp` | 137 | `pike session {list,search,export,import,delete}` stdout wrappers over `SessionDirectory` | **Management CLI cut lever** |

### 2.3 `pike_support` — 36 files, 7,583 LOC (`include/pike/support/`: 2,626 LOC; `src/support/`: 4,957 LOC)

| File | LOC | Primary Symbols & Role | Classification |
| :--- | ---: | :--- | :--- |
| `include/pike/support/EventLoop.hpp` | 173 | `OpId`, `AsyncOp`, `EventLoop` (`epoll` + `timerfd` + `RunUntil` + `DescribePending`) | **Core red line (ADR-0001)** |
| `src/support/EventLoop.cpp` | 428 | `EventLoop` implementation + `DescribePending`/`DescribeEpollEvents` (~115 LOC) | **Core red line (ADR-0001)** |
| `include/pike/support/OffloadPool.hpp` | 225 | `OffloadPool`, `RunAwaiter<R, Fn>` | **Core red line (ADR-0001)** |
| `src/support/OffloadPool.cpp` | 276 | `eventfd`-signaled worker pool + `CreateInline` + worker signal masking | **Core red line (ADR-0001)** |
| `include/pike/support/Task.hpp` | 882 | `Task<T>`, `Task<void>`, `Sleep`, `WhenAll` (tuple + vector), `StartTask`, `DetachedTaskDriver` | **Core red line** (trimmable ~150 LOC) |
| `include/pike/support/ProcDriver.hpp` | 234 | `ProcDriver`, `Outcome`, `SpawnConfig`, `Spawn`, `Cancel`, `WriteStdin`, `CloseStdin` | **Core red line** (`stdin_pipe` MCP-only) |
| `src/support/ProcDriver.cpp` | 1,474 | `fork`/`setsid`/`pidfd`/`ReapEntry`/`TimedReaper`, `WriteStdin` (~230 LOC), orphan pipe drain (~95 LOC), 3x duplicated cleanup | **Core red line** (trimmable ~125–355 LOC) |
| `include/pike/support/HttpClient.hpp` | 155 | `HttpHeader`, `HttpResponse`, `HttpRequest`, `HttpTransferResult`, `HttpClient` | Core transport (trim `PIKE_TRACE` docs/API) |
| `src/support/HttpClient.cpp` | 396 | `TraceFile` (`PIKE_TRACE` recorder, ~260 LOC), `StartBuffered` (~50 LOC), Pimpl forwarding to `CurlDriver` | **Cut `PIKE_TRACE` + merge `CurlDriver`** |
| `src/support/CurlDriver.hpp` | 35 | Private `CurlDriver` Pimpl header (used only by `HttpClient.cpp`) | **Merge into `HttpClient.cpp`** |
| `src/support/CurlDriver.cpp` | 575 | libcurl multi-socket + `timerfd` reactor adapter, header block parser, error mapping | Core transport |
| `include/pike/support/Result.hpp` | 225 | `ErrorCode`, `SourceLoc`, `ErrorFrame`, `Error`, `Result<T>`, `Status`, `ErrorBuilder`, `PIKE_TRY*` | Core primitive (trimmable ~175 LOC) |
| `src/support/Result.cpp` | 295 | `Error`/`ErrorBuilder` methods, `ErrorCodeName`, `ErrorCodeFromName` (23-branch if-chain), `FormatError` | Core primitive (trimmable) |
| `include/pike/support/CancelToken.hpp` | 118 | `CancelToken`, `CancelToken::Registration`, `CancelSource` | Core ADR-0001 primitive |
| `src/support/CancelToken.cpp` | 82 | Registration vector management and idempotent `Cancel()` | Core ADR-0001 primitive |
| `include/pike/support/CancelSlot.hpp` | 80 | `CancelSlot` generation-guarded re-entrancy-safe async slot (3 files) | Core async helper |
| `include/pike/support/LifetimeGuard.hpp` | 84 | `WeakHandle<T>`, `LifetimeOwner<T>`, `PIKE_LIFETIMEBOUND` | Core async lifetime primitive |
| `include/pike/support/UniqueFd.hpp` | 93 | `UniqueFd`, `UniqueFile`, `OpenFile`, `CloseFile`, `ReadFileToString` | Core RAII primitive |
| `src/support/UniqueFd.cpp` | 43 | `ReadFileToString` | Core RAII primitive |
| `include/pike/support/FileUtils.hpp` | 57 | `AtomicWriteOptions`, `DirectoryOfPath`, `WriteAllFd`, `MakeDirectories`, `WriteFileAtomically`, `VerifySecureRegularFile`, `ReadSecureRegularFile` | Core + ADR-0008 security helpers |
| `src/support/FileUtils.cpp` | 289 | Atomic write + `mkdir -p` (~130 LOC) + `0600`/symlink secure read (~105 LOC, sole caller `ProviderCredentialStore.cpp`) | Core (trimmable ~45–150 LOC) |
| `include/pike/support/FileLock.hpp` | 42 | `AdvisoryFileLock` (`flock(2)` RAII guard) | Narrow utility (2 callers: `ProviderCredentialStore`, `ProjectTrust`) |
| `src/support/FileLock.cpp` | 70 | Non-blocking `O_NOFOLLOW` + `fchmod(0600)` + `flock(LOCK_NB)` | Narrow utility |
| `include/pike/support/PathUtils.hpp` | 22 | `NormalizePathInput`, `ResolvePathToCwd` | Narrow utility (3 callers) |
| `src/support/PathUtils.cpp` | 176 | `NormalizeUnicodeSpaces`, `ResolveHomeDir` (`getpwuid_r` retry loop), `ResolvePathToCwd` | Trimmable (~55 LOC) |
| `include/pike/support/ImageUtils.hpp` | 38 | `ImageDimensions`, `DetectSupportedImageMimeType`, `ParseImageDimensions`, `Base64Encode`, `Base64Decode`, `FormatImageReadNote` | Core multimodal + ADR-0009 gate |
| `src/support/ImageUtils.cpp` | 383 | PNG/APNG/JPEG/GIF/WebP/BMP magic + dimension parsers (~230 LOC), Base64 encode/decode (~90 LOC), `FormatImageReadNote` (~27 LOC) | Keep trimmed (~60–80 LOC cut if BMP/APNG/hint trimmed) |
| `include/pike/support/Utf8.hpp` | 61 | `IsContinuationByte`, `SequenceLength`, `IsValidSequence`, `DecodeNext`, `AppendCodepoint`, `SafeCutHead`, `SafeCutTail`, `SanitizePerByte` | Core UTF-8 utility (keep) |
| `src/support/Utf8.cpp` | 224 | UTF-8 decoder/encoder/boundary-safe truncation/per-byte sanitizer | Core UTF-8 utility (keep) |
| `include/pike/support/Sha256.hpp` | 16 | `Sha256Digest`, `Sha256Hex` | **MCP-only dead/replaceable lever** |
| `src/support/Sha256.cpp` | 123 | Self-rolled FIPS 180-4 SHA-256 (sole callers: `McpOAuth.cpp`, `McpToolSource.cpp`) | **MCP-only dead/replaceable lever** |
| `include/pike/support/StrFormat.hpp` | 22 | `StrCat`, `StrAppend`, `FormatFixed1`, `FormatGeneral`, `FormatGeneral3`, `FormatHexPrefix`, `FormatHex16` | Lean utility (11 files) |
| `src/support/StrFormat.cpp` | 88 | `snprintf`-backed formatters avoiding `<format>` template bloat | Lean utility |
| `include/pike/support/StringUtils.hpp` | 72 | `kUtf8Bom`, `IsAsciiSpace`, `TrimAscii`, `HasNonWhitespace`, `ToLowerAscii`, `EqualsIgnoreCaseAscii`, `StripUtf8BomView` | Lean utility (reused inconsistently) |
| `include/pike/support/Overloaded.hpp` | 14 | `Overloaded` `std::visit` helper | Core C++23 helper |
| `include/pike/support/Version.hpp` | 13 | `kVersion` constant | Core constant |

---

## 3. Detailed Subsystem Breakdown

### 3.1 `pike_ai` (8,492 LOC)

#### A. `ProviderAdapters.cpp` (1,616 LOC) + 4 Adapter Headers (216 LOC) + `AdapterCommon` (523 LOC) + `SseParser` (234 LOC)
- **What it actually costs:** `ProviderAdapters.cpp` is reasonably dense for four distinct streaming wire protocols:
  - Shared helpers + `StreamDecoderBase` + `MakeSseRequest` + `LaunchDecoderStream`: lines 29–226 (~198 LOC).
  - Anthropic Messages (`/v1/messages`, `cache_control` breakpoints, `thinking`/`redacted_thinking` signatures, `tool_use`/`tool_result` coalescing): lines 228–485 & 1120–1262 (~400 LOC).
  - OpenAI Responses (`/v1/responses`, `store: false`, `reasoning.encrypted_content`, `prompt_cache_key`, `function_call`/`function_call_output`): lines 486–782 & 1266–1347 (~378 LOC).
  - Gemini `generateContent` (`:streamGenerateContent?alt=sse`, `SanitizeGeminiSchema`, `thoughtSignature` propagation, `inlineData`, `functionCall`/`functionResponse`): lines 784–1001 & 1351–1496 (~364 LOC).
  - OpenAI Chat Completions (`/v1/chat/completions`, request encoder + thin `CompatDecoder` wrapping `OpenAiStreamDecoder`): lines 1003–1088 & 1500–1615 (~201 LOC).
- **Structural duplication & dead code:**
  - The four public headers (`AnthropicAdapter.hpp` 54, `GeminiAdapter.hpp` 55, `OpenAiCompatAdapter.hpp` 53, `OpenAiResponsesAdapter.hpp` 54 = **216 LOC**) are nearly byte-identical Pimpl wrappers whose `Config` structs repeat the same 9 fields (`base_url`, `api_key`, `require_api_key`, `extra_headers`, `pricing`, timeouts, `max_sse_buffer_bytes`). Outside `src/ai/ProviderAdapters.cpp` and `src/ai/ModelRouter.cpp`, **zero production files** include or instantiate these four classes directly. Collapsing them into one `ProtocolAdapterConfig` + `CreateProtocolAdapter(ProviderProtocol, ...)` factory (or one internal header) removes ~200–250 LOC cleanly.
  - `src/ai/AdapterCommon.cpp:288,315` has dead plumbing: `ActiveHttpStreams::StartSseStream` accepts `ProviderAdapter::EventCallback on_event`, discards it with `(void)on_event;`, and declares `bool emitted_any{false};` in `StreamContext` without ever setting it (each decoder tracks `emitted_any_` separately).
  - `include/pike/ai/Thinking.hpp:48-67` reimplements `ai_detail::LowerAscii` and `ai_detail::EqualsIgnoreCase` instead of using `pike/support/StringUtils.hpp` (`EqualsIgnoreCaseAscii`).
  - `SseParser.{hpp,cpp}` (234 LOC) is crisp, bounded, byte-safe, and shared by all adapters and `MockAdapter` — **keep as-is**.

#### B. `OpenAiStreamDecoder.{hpp,cpp}` (761 LOC)
- This single protocol's decoder is **larger than the Anthropic and Gemini stream decoders combined** (`AnthropicStreamDecoder`: ~160 LOC; `OpenAiResponsesStreamDecoder`: ~165 LOC; `GeminiStreamDecoder`: ~105 LOC).
- Exact weight breakdown inside `src/ai/OpenAiStreamDecoder.cpp`:
  - `openai_stream_wire::*` reflection structs (`ChunkUsage` alone has **25 optional fields** covering both snake_case and camelCase gateway aliases like `cacheRead`/`cache_read`, `cacheWrite`/`cache_write`, `totalTokens`/`total_tokens`, `prompt_cache_hit_tokens`, `num_cached_tokens`, `upstream_inference_*`): lines 19–143 (**125 LOC**).
  - `DecodeUsageCost` + `DecodeUsage`: lines 220–386 (**167 LOC**) reconciling dual scalar/object `cost`, `cost_details`, and split-vs-inclusive cache-token heuristics.
  - OpenRouter `reasoning_details` multi-chunk accumulation & JSON re-serialization (`PendingReasoningDetail`, `FlushPendingReasoningDetails`, `MergeWireReasoningDetails`, `MergeReasoningDetailCommon`, `WireReasoningDetailSize`): lines 41–50 in `.hpp` + lines 205–218, 466–496, 510–591 in `.cpp` (**~155 LOC**).
  - `MapErrorCode` (lines 169–188) duplicates `detail::ClassifyStreamErrorFields` in `AdapterCommon.cpp` (lines 146–183).
- **Cut lever:** Rewriting `OpenAiStreamDecoder` on `StreamDecoderBase` in `ProviderAdapters.cpp` (standard OpenAI `delta.content`, `delta.reasoning_content`/`delta.reasoning`, `delta.tool_calls`, standard `usage.prompt_tokens`/`completion_tokens`/`prompt_tokens_details.cached_tokens`/`completion_tokens_details.reasoning_tokens`, delegating error classification to `ClassifyStreamErrorFields`, and dropping legacy camelCase gateway aliases and OpenRouter `reasoning_details` merging) cuts **~480–540 LOC** while keeping OpenAI-compatible streaming (OpenRouter, vLLM, llama.cpp, LiteLLM) functional.

#### C. `MockAdapter.{hpp,cpp}` (631 LOC)
- **ADR-0011 hard constraint:** `MockAdapter` is Pike's offline E2E/unit test seam (`PIKE_MOCK_SSE`, `PIKE_MOCK_SSE_DIR`, `PIKE_MOCK_ERROR`, `PIKE_MOCK_CAPTURE_DIR`, `PIKE_MOCK_MODELS`). It must stay, but it carries two pockets of avoidable bloat:
  - `mock_capture::*` (`CaptureContentBlock`, `CaptureAssistantBlock`, `CaptureMessage`, `CaptureCachePlan`, `CaptureRequest`, `BuildCaptureMessage`, `WriteRequestCapture`, lines 30–76 & 130–251 = **~169 LOC**): hand-maps `InferenceRequest` into 5 mirror structs just to serialize `request-<n>.json` for CLI E2E assertions.
  - `ParseMockModelsFromEnv` + `ParseSingleMockModel` + `ParseMockModalities` + `ParseMockReasoningLevels` (lines 379–477 = **~99 LOC**): hand-rolled `glz::generic` parser duplicating `CatalogParser.cpp`.
- Simplifying request capture (e.g., direct `glz::obj` emission) and deserializing `PIKE_MOCK_MODELS` via a tiny reflected struct (or removing `PIKE_MOCK_MODELS` if ADR-0008 catalog is simplified) saves **~150–200 LOC**.

#### D. ADR-0008 Stack: `ModelCatalog` (1,485) + `CatalogParser` (543) + `ModelRouter` (875) + `ModelResolver` (657) + `ModelInfo`/`ProviderTypes` (278) = **3,838 LOC in `pike_ai`**
- **Cost vs. Value Audit:**
  - **`ModelCatalog.{hpp,cpp}` (1,485 LOC):**
    - `model-catalog-cache.json` wire schema, serialization, bounded FD reader, atomic writer (`CachedModelWire`, `ToCachedModelWire`, `FromCachedModelWire`, `LoadCache`, `SaveCache`): **~310 LOC**.
    - Async multi-provider refresh state machine (`PrepareRefreshFetches`, `ApplyProviderRefreshResponse`, `StartRefreshTargets` with `If-None-Match` ETag `304`, TTL checks, cancellation): **~310 LOC**.
    - 4-tier provenance merging (`ResolveModelFromTiers` tracking 4 separate `MetadataProvenance` fields per model: overall, `context_window_provenance`, `pricing_provenance`, `reasoning_provenance`): **~120 LOC**.
    - `ProviderStatus` readiness reporting (`BuildProviderStatus`, `AllKnownProviderNames`, `ProviderStatuses`): **~100 LOC**.
    - `InferFamilyHeuristics` (hardcoded prefix table for Claude 4/3.7/3.5, GPT-5/4.1/4o, o1/o3/o4, Gemini 2.5/3/2.0, DeepSeek-R1/QwQ): **~95 LOC**.
    - *Reality check:* Live `/models` endpoints for Anthropic and OpenAI return **minimal metadata** (often just `id` and `created`, with zero pricing and often zero context window or reasoning levels), so Pike ends up falling back to `InferFamilyHeuristics` or operator `config.json` declarations anyway! Meanwhile, the 4-tier provenance + disk cache + ETag `304` + async refresh machinery costs **~1,900+ LOC** across `ModelCatalog` + `CatalogParser`, plus another **~4,500+ LOC** across `ProviderCommand`, `ListModelsCommand`, `ProviderManager`, `ProviderCredentialStore`, and `TUI ProviderOverlay`.
  - **`CatalogParser.{hpp,cpp}` (543 LOC):** Parses `/models` across 4 vendor JSON shapes (`data[]`, `models[]`, root array, `top_provider`, `architecture.modality`, `supported_parameters`, `supportedGenerationMethods`, OpenRouter per-token pricing strings vs per-million numbers). Entirely removable if live `/models` discovery is cut (or reducible to ~100 LOC if only basic `{id}` listing is kept).
  - **`ModelRouter.{hpp,cpp}` (875 LOC):**
    - Actually needed for multi-provider routing: `ProviderProtocolName`/`ParseProviderProtocol`, `IsLoopbackUrl`, `ResolveProviderAuth`, `BuildAdapter`, `StartStream`/`Cancel`, and basic `<provider>/<model>` prefix dispatch (**~320–350 LOC**).
    - Avoidable weight: **~130 LOC** of pass-through methods wrapping `ModelCatalog` (`ProviderStatuses`, `HasProviderCache`, `IsProviderCacheStale`, `LoadCatalogCache`, `LastCacheLoadReport`, `AvailableModels`, `StartRefreshCatalog` overloads), plus **~200 LOC** of multi-stage fallback routing (`ResolveRouteExplicit` checking bare catalog entries, family-prefix guessing, `openrouter` nested-slash special-casing, and active-model defaults across empty catalogs).
  - **`ModelResolver.{hpp,cpp}` (657 LOC):**
    - `ResolveCliModel` (fuzzy substring + dated `-YYYYMMDD` vs `-latest` alias tie-breaking + ambiguity formatting) and `ResolveModelScope` (`--models` comma-separated globs with `:<thinking>` suffixes + `GlobMatchImpl`/`MatchBracketClass` = **75 LOC** of self-rolled glob matching when POSIX `<fnmatch.h>` `fnmatch(pat, text, FNM_CASEFOLD)` exists in glibc!).
    - `FuzzyFilterModels` (multi-token subsequence matcher) + `FormatTokenCount`.
    - If Pike requires explicit `<provider>/<model>` (or exact/simple prefix match) and drops `--models` glob cycling, `ModelResolver` shrinks from 657 LOC to **~80–100 LOC** (or 0 LOC if folded into `ModelRouter`).
  - **Confirmed dead fields in `ModelInfo.hpp` (204 LOC):**
    - `PromptCacheMetadata` (`short_ttl_seconds`, `long_ttl_seconds`, lines 98–102) is **100% dead** — copied across `ModelInfo`, `DeclaredModelEntry`, `CachedModelWire`, and `ModelCatalog.cpp`, never populated or read anywhere in `src/`.
    - `ModelKind` (`kChat`, `kClassifier`, `kImage`, lines 14–47) is **effectively dead** — `kClassifier` and `kImage` are never constructed anywhere in `src/`, yet 8+ call sites filter `model.kind == ModelKind::kChat`.
    - `cache_write_1h` / `cache_write_1h_per_million` and `total_from_provider` ripple across 7+ files for marginal cost-display precision.

---

### 3.2 `pike_cli` (6,664 LOC)

True LOC cost of every CLI mode and management subcommand (including its direct parsing share in `CliApp.cpp`):

| CLI Surface | Primary Files (LOC) | `CliApp.cpp` / `HeadlessRuntime.hpp` Share | True Total Cost in `pike_cli` | Value vs. Cut Assessment |
| :--- | :--- | :--- | ---: | :--- |
| **`--mode rpc`** | `RpcMode.{hpp,cpp}` (1,318) | ~25 LOC in `CliApp.cpp` + shared `JsonEventStream` (854) & `ReactorLineWriter` (155) | **1,343 LOC standalone / 2,352 LOC with JSON stream** | **Top cut lever.** 34 camelCase `pi`-compat commands (`export_html` is a stub returning "not supported" at `RpcMode.cpp:768`!). Breaking changes explicitly allowed. |
| **`--mode json`** | `JsonEventStream.{hpp,cpp}` (854) | ~75 LOC in `PrintMode.cpp` + `ReactorLineWriter` (~155 LOC in `HeadlessRuntime.hpp`) | **~1,084 LOC** (shared with RPC) | **High cut lever.** Emits 20+ camelCase synthetic `pi`-compat event types (`assistantMessageEvent`, `cacheRead`, `totalTokens`). Drop outright or replace with thin ~200 LOC `snake_case` JSONL if machine scripting is needed. |
| **`pike provider ...`** | `ProviderCommand.{hpp,cpp}` (1,282) | ~15 LOC in `CliApp.cpp` | **1,297 LOC** (+3,078 LOC cross-layer) | **Top cut lever (ADR-0008).** ~350 LOC is an interactive TTY wizard (`ScopedEchoOff`, numbered menus, insecure HTTP confirm, default model picker); ~100 LOC duplicates table formatting (`DisplayWidth`/`PadRight`) from `ListModelsCommand.cpp`; ~90 LOC is `--json` wire structs. Users can edit `config.json` + export env vars. |
| **`pike mcp ...`** | `McpCommand.{hpp,cpp}` (926) | ~15 LOC in `CliApp.cpp` | **941 LOC** *(cross-ref `#56`)* | **Cut lever (xref `#56` / `#60`).** Full CRUD + OAuth `login`/`logout` + `--json` list + 15+ CLI flags for writing `mcp.json`. Cut under both full MCP removal and minimal stdio-only MCP. |
| **`pike --list-models`** | `ListModelsCommand.{hpp,cpp}` (283) | ~45 LOC in `CliApp.cpp` | **328 LOC** | **ADR-0008 cut lever.** Displays 7-column catalog table + dimmed inactive presets. Drop or collapse into a 40-line configured-providers dump if ADR-0008 is simplified. |
| **`pike session ...`** | `SessionCliCommand.{hpp,cpp}` (172) | `ParseSessionSubcommand` (lines 665–797 = **133 LOC**) | **305 LOC** | **Clean cut lever.** Wraps `SessionDirectory` (`list|search|export|import|delete`). Sessions are plain `.jsonl` files in a directory; users can use interactive resume or standard Unix tools (`ls`/`rg`/`rm`). |
| **`-p` / `--mode text` (`PrintMode`)** | `PrintMode.{hpp,cpp}` (476) | `OpenHeadlessRuntime` (~20 LOC in `HeadlessRuntime.hpp`) | **~420 LOC** (excl. `--mode json` wiring) | **Keep.** Lean, high-value non-interactive scripting mode. Note: ~55 LOC in `BuildPrintInput` handles `@file` text/image attachments (`PrintMode.cpp:128-162`). |
| **`CliApp` parser & flag matrix** | `CliApp.{hpp,cpp}` (1,150) | — | **~900 LOC** (excl. subcommands above) | **Heavy trim lever.** Core parser (`FlagDef`/`OptionDef`/`CliGrammar`/`TryApply*`) is only ~140 LOC; the rest is **38 flags/options** (`--models`, `--tui-mode`, `--theme`/`--use-theme`/`--no-themes`, `--prompt-template`/`--no-prompt-templates`, `--skill`/`--no-skills`, `--tools`/`--exclude-tools`/`--no-builtin-tools`/`--no-tools`/`--no-mcp`, `--fork`/`--session-id`/`--session-dir`/`--name`, `--approve`/`--no-approve`, `--refresh`/`--all`) + validation conflict matrices. |

**Key `cli` observations:**
- `JsonEventStream.cpp` (792 LOC) and `RpcMode.cpp` (1,260 LOC) violate Pike's own `snake_case` SSOT rule (AGENTS.md Rule 5) by carrying an entire **camelCase `pi`-compatibility wire translation layer** (`cacheRead`, `cacheWrite`, `totalTokens`, `toolCallId`, `streamingBehavior`, `customInstructions`, `excludeFromContext`, `firstKeptEntryId`, `EncodeWireSessionTreeJson`, `EncodeWireModelJson`). Because breaking simplifications to `--mode json`/`--mode rpc` are explicitly authorized in `#54`, dropping `RpcMode` + `JsonEventStream` + `ReactorLineWriter` immediately removes **~2,400 LOC** in `pike_cli` with zero impact on interactive TUI or `-p` print mode.
- `CliApp.cpp:403-415` reimplements `TrimWhitespace` instead of using `pike::TrimAscii` from `StringUtils.hpp`, and `ListModelsCommand.cpp:47-65` & `ProviderCommand.cpp:218-234` duplicate `DisplayWidth`/`PadRight`.

---

### 3.3 `pike_support` (7,583 LOC)

#### A. Core Runtime Floor (ADR-0001 Red Lines — Keep)
- **`EventLoop.{hpp,cpp}` (601 LOC):** Compact `epoll` + `timerfd` reactor, `kCompletedRingSize` bounded ring, non-reentrant `RunUntil`. Only ~115 LOC (`DescribePending` + `DescribeEpollEvents` + `DescribeDeadlineDistance`) is diagnostic formatting — valuable for ADR-0005 timeout failure diagnostics and `tests/support/TestUtils.hpp:124` idle-reactor assertions; keep (or minor trim of ~35 LOC by printing hex masks instead of a 15-entry symbolic epoll bit table).
- **`OffloadPool.{hpp,cpp}` (501 LOC):** Very lean (`eventfd` + bounded worker pool + `CreateInline` + worker signal masking). **Keep as-is.**
- **`CancelToken.{hpp,cpp}` (200 LOC), `CancelSlot.hpp` (80 LOC), `LifetimeGuard.hpp` (84 LOC), `UniqueFd.{hpp,cpp}` (136 LOC), `StrFormat.{hpp,cpp}` (110 LOC), `StringUtils.hpp` (72 LOC), `Overloaded.hpp` (14 LOC), `Version.hpp` (13 LOC):** Lean shared primitives (**709 LOC across 13 files**). **Keep as-is.**
- **`Utf8.{hpp,cpp}` (285 LOC):** Self-contained, zero-dep UTF-8 validator, decoder, encoder, `SafeCutHead`/`SafeCutTail`, and `SanitizePerByte`. **Keep as-is.**

#### B. Core Runtime with Clean Simplification / Dead-Code Levers
- **`ProcDriver.{hpp,cpp}` (1,708 LOC — ADR-0001 red line stays, but trimmable by ~125–355 LOC):**
  - **MCP-only dead code (~230 LOC):** `SpawnConfig::stdin_pipe`, `WriteStdin`, `SetStdinWritableCallback`, `CloseStdin`, `ArmStdinWritable`, `OnStdinWritable`, `CloseChildStdin`, `WriteNoSigpipe` (`ProcDriver.cpp:366-392, 838-990`, plus `ProcDriver.hpp:95,146,189-199`). Primary-source grep confirms **`src/tools/McpStdioClient.cpp` is the SOLE production caller** in the entire repository. If `#60` chooses full MCP removal, all ~230 LOC of bidirectional stdin-pipe machinery can be deleted cleanly.
  - **Duplicated teardown (~90 LOC):** Cancelling all 5 timers (`exec_confirm_timer_op`, `timer_op`, `grace_timer_op`, `orphan_drain_timer_op`, `deferred_finish_timer_op`) and unregistering/closing all 4 FDs (`exec_read`, `out_read`, `err_read`, `in_write`) is copy-pasted **three times**: `~ProcDriver()` (`lines 469-513`), `AbortConfirmingPipesAndTimers()` (`lines 1200-1235`), and `Finalize()` (`lines 1410-1440`). Extracting one `CleanupChildHandles(EventLoop&, Child&)` helper removes ~90 LOC with zero behavioral change.
  - **Redundant pipe wrapper (~35 LOC):** `OwnedPipe` (`lines 38-84`, 47 LOC) reimplements move-only FD ownership already provided by `pike::UniqueFd` (2 `UniqueFd`s replace it in ~10 LOC).
  - **Cross-ref `#61` (ADR-0010):** `OnOrphanPipeDrainExpired` + `orphan_pipe_drain_window` (`lines 1073-1133, 1387-1395`, ~95 LOC) exists solely for ADR-0010 `bash` orphan-pipe handling — keep unless `#61` simplifies ADR-0010.
- **`HttpClient.{hpp,cpp}` (551 LOC) + `CurlDriver.{hpp,cpp}` (610 LOC) = 1,161 LOC:**
  - **`PIKE_TRACE` recorder (~260 LOC):** `TraceFile`, `OpenTracePaths`, `ClaimTracePath`, `ReleaseTracePath`, `IsCredentialHeader`, `PerRequestTracePath`, `CreateUntraced`, `Tracing()` (`HttpClient.cpp:24-223, 243-322` + doc/API surface in `HttpClient.hpp:69-110, 140-141`). Only used as a developer fixture-recording env var; **zero runtime features depend on it**, and `TuiProviders.cpp`, `ProviderManager.cpp`, and `McpOAuth.cpp` all explicitly bypass it via `CreateUntraced()`. Removing `PIKE_TRACE` eliminates ~260 LOC plus global static `OpenTracePaths()` state.
  - **Double-Pimpl indirection (~60 LOC):** `CurlDriver` is strictly private (`src/support/CurlDriver.hpp` is not in `include/`), yet `HttpClient` owns a Pimpl (`HttpClient::Impl`) that wraps `CurlDriver` which owns another Pimpl (`CurlDriver::Impl`). Folding `CurlDriver.cpp` directly into `HttpClient.cpp` removes `CurlDriver.hpp` and one full Pimpl layer (~60 LOC).
- **`Task.hpp` (882 LOC):**
  - `WhenAllTupleAwaiter` (`lines 560-621, 842-845`, **~66 LOC**) has **zero production callers** — both production callers (`src/tools/ToolPipeline.cpp:1112`, `src/tools/BashExecutor.cpp:894`) use `WhenAll(std::vector<Task<T>>)`.
  - `Task<T>` (`lines 189-290`) and `Task<void>` (`lines 292-384`) duplicate ~85 lines of identical move/destructor/`Awaiter`/`SetExecState` boilerplate that can share a `TaskBase<Derived, Promise>` or `std::conditional_t<std::is_void_v<T>, ...>` specialization (**~85 LOC saved**).
- **`Result.{hpp,cpp}` (520 LOC):**
  - `ErrorCode::kDatabaseError` (`Result.hpp:34`, `Result.cpp:210,282`) has **zero callers** in the entire repository (leftover from an obsolete SQLite prototype).
  - `ErrorCodeName` + `ErrorCodeFromName` (`Result.cpp:168-291`, **124 LOC**) uses a switch plus a 23-branch `if` ladder; replacing with a single `constexpr std::array<std::pair<ErrorCode, std::string_view>, N>` table cuts **~95 LOC**.
  - `ErrorBuilder` lvalue/rvalue overload duplication + `SourceLoc`/`ErrorFrame` (`Result.hpp:39-166`, `Result.cpp:14-166`): trimming lvalue/rvalue duplicate fluent overloads and simplifying `ErrorBuilder` saves **~80–120 LOC** while keeping `Result<T>`, `Status`, `PIKE_TRY`, `PIKE_ASSIGN_OR_RETURN`, and structured `ErrorCode` intact.
- **`FileUtils.{hpp,cpp}` (346 LOC) + `FileLock.{hpp,cpp}` (112 LOC) + `PathUtils.{hpp,cpp}` (198 LOC):**
  - `VerifySecureRegularFile` + `ReadSecureRegularFile` (`FileUtils.cpp:27-48, 213-287`, **~105 LOC**) has a **single production caller**: `src/config/ProviderCredentialStore.cpp`. Removable if ADR-0008 credential store is dropped.
  - `MakeDirectories` (`FileUtils.cpp:83-131`, **49 LOC**) hand-walks path components calling `mkdir`/`stat`; `std::filesystem::create_directories(path, ec)` replaces it in ~8 LOC (**-40 LOC**).
  - `AdvisoryFileLock` (`FileLock.{hpp,cpp}`, **112 LOC**) has only 2 production callers: `ProviderCredentialStore.cpp` and `ProjectTrust.cpp`. If both are simplified/removed in `#62`/`#63`, `FileLock` is removable.
  - `PathUtils.cpp` (176 LOC): duplicates `TrimAsciiWhitespace` (`lines 19-29`), includes `NormalizeUnicodeSpaces` (`lines 31-63`, 33 LOC) and a `getpwuid_r` retry loop (`lines 70-92`, 23 LOC); trimming saves **~55 LOC**.
- **`Sha256.{hpp,cpp}` (139 LOC):**
  - Primary-source grep confirms **only two callers in the entire repo**: `src/tools/McpOAuth.cpp:574` (PKCE S256) and `src/tools/McpToolSource.cpp:391` (an 8-hex-char tool-name collision suffix!).
  - Under `#60`: if MCP is removed, delete `Sha256.{hpp,cpp}` (**-139 LOC**). If stdio-only MCP is kept without OAuth, replace `McpToolSource.cpp`'s 8-char suffix with a 5-line FNV-1a hash and delete `Sha256.{hpp,cpp}` (**-139 LOC**). Even if OAuth stays, replacing `Sha256.cpp` with OpenSSL `libcrypto` (`EVP_Digest`/`SHA256`, already linked via `libcurl.so`) cuts **~105 LOC**.
- **`ImageUtils.{hpp,cpp}` (421 LOC):**
  - Breakdown: magic-byte MIME detection (`DetectSupportedImageMimeType`, `IsPng`, `IsAnimatedPng`, `IsBmp`: ~110 LOC), pixel dimension parsing (`ParseJpegDimensions`, `ParseWebpDimensions`, PNG/GIF/BMP in `ParseImageDimensions`: ~120 LOC), `Base64Encode`/`Base64Decode` (~90 LOC), `FormatImageReadNote` (~27 LOC).
  - Called by `PrintMode.cpp`, `BuiltinFileTools.cpp`, `BuiltinSearchTools.cpp`, `TuiController.cpp`, `TranscriptView.cpp`, `TerminalCapabilities.cpp`, and `McpOAuth.cpp`. Dropping BMP/APNG edge checks and `FormatImageReadNote` resize-hint formatting (if `#61` simplifies ADR-0009) trims **~60–80 LOC**.

---

## 4. Candidate Zero-Exception Library Replacement Audit

Checked against `cmake/Dependencies.cmake` (currently pinned: `doctest`, `glaze`, `md4c`, plus system `CURL::libcurl`) and host system linkage (`ldd /usr/lib/libcurl.so` confirms `libcrypto.so.3` / OpenSSL `3.6.5` and `libz.so.1` are already dynamically linked into the `pike` binary via `libcurl`):

| Self-Rolled Component | Current LOC | Candidate Library | Zero-Exc / Single-Bin Fit | Est. Net LOC Saved | Verdict |
| :--- | ---: | :--- | :--- | ---: | :--- |
| `src/support/Sha256.cpp` | 123 (+16 `.hpp`) | **OpenSSL `libcrypto`** (`<openssl/sha.h>` / `EVP_Digest`) | Yes — C API, already linked via `CURL::libcurl` | **~105 LOC** (or **139 LOC** if deleted via `#60`) | **Recommend deletion via `#60`; else `libcrypto`.** |
| `src/ai/ModelResolver.cpp` `GlobMatchImpl` | 75 | **POSIX glibc `<fnmatch.h>`** (`fnmatch(..., FNM_CASEFOLD)`) | Yes — built into libc, zero new dep | **~70 LOC** | **Recommend** (if glob scoping survives L1). |
| `src/support/ImageUtils.cpp` Base64 | ~90 | OpenSSL `libcrypto` (`EVP_EncodeBlock` / `EVP_DecodeBlock`) | Yes, but `EVP_DecodeBlock` has padding/whitespace quirks requiring wrapper | **~40–45 LOC** | **Marginal** — only worth doing if `libcrypto` is already linked directly. |
| `src/support/ImageUtils.cpp` MIME + dimensions | ~230 | `stb_image.h` (`stbi_info_from_memory`) or `libpng`/`libjpeg`/`libwebp` | **Poor** — `stb_image.h` is ~8k LOC and pulls full decoders (violates ADR-0009 zero-codec gate); system codecs add 4 deps | Negative complexity | **Reject.** Keep trimmed header-offset parser (~150 LOC). |
| `src/cli/CliApp.cpp` option parser | ~140 engine / 1,056 total | `CLI11`, `cxxopts`, `argparse`, or glibc `getopt_long` | `CLI11`/`cxxopts` require C++ exceptions (`cmake/Dependencies.cmake:280`); `getopt_long` doesn't simplify flag validation/conflict rules | **~50–80 LOC** | **Reject.** Cut flags/subcommands instead (saves 500–650 LOC). |
| `src/support/Utf8.{hpp,cpp}` | 285 | `utf8proc` / ICU | ICU is massive; `utf8proc` is C (~350 KiB tables) and overkill for 6 byte-boundary helpers | ~100 LOC at high binary-size cost | **Reject for `support`** (evaluate `utf8proc` only in `#59` if TUI grapheme/wcwidth needs it). |
| `src/ai/SseParser.{hpp,cpp}` | 234 | None standard in C/C++ | — | 0 | **Keep** — already minimal and tested. |
| `src/support/CurlDriver.cpp` | 575 | Already uses `CURL::libcurl` | Already optimal | 0 | **Keep** (merge into `HttpClient.cpp`). |

---

## 5. Ranked Cut, Simplification, and Replacement Levers

Estimates below are **non-overlapping** inside the audited 22,739 LOC (`ai` + `cli` + `support`). Cross-layer effects outside these three directories are called out separately so `#64` can budget cleanly without double-counting.

| Rank | Lever | Scope & Exact Targets | Est. Direct LOC Saved (`ai`+`cli`+`support`) | Cross-Layer Ripple (tracked in `#56`/`#57`/`#59`/`#62`) | Risk / Trade-Off |
| :---: | :--- | :--- | ---: | ---: | :--- |
| **1** | **L1a: Reopen ADR-0008 (Aggressive)** | Replace `ModelCatalog` disk cache/ETag/4-tier provenance (`ModelCatalog.{hpp,cpp}` 1,485 -> ~120), drop `CatalogParser.{hpp,cpp}` (-543), drop `ProviderCommand.{hpp,cpp}` (-1,282), drop/stub `ListModelsCommand.{hpp,cpp}` (-223..283), slim `ModelResolver.{hpp,cpp}` (657 -> ~100), slim `ModelRouter.{hpp,cpp}` (875 -> ~350), strip dead `ModelKind`/`PromptCacheMetadata`/`MetadataProvenance` from `ModelInfo.hpp` (-158), drop `ReadSecureRegularFile`/`VerifySecureRegularFile` in `FileUtils.cpp` (-105). | **~4,750–4,820** | **~3,078 LOC** (`ProviderManager`, `ProviderConfigBridge`, `ProviderCredentialStore`, `TuiProviders`, `ProviderOverlay`) | Operators configure providers in `config.json` + env vars (or simple key file) and pass `<provider>/<model>` directly; loses live `/models` discovery, `pike provider` wizard, and fuzzy `--models` glob cycling. |
| *1b* | *L1b: Reopen ADR-0008 (Moderate alternative to L1a)* | Keep simple one-shot `/models` fetch + basic provider auth, but drop disk cache/ETag/TTL, 4-tier provenance, `ProviderCommand` interactive TTY wizard (~350 LOC), `ModelResolver` glob/fuzzy engine, and dead `ModelInfo` fields. | *~2,200–2,600* | *~1,500 LOC* | Preserves basic discovery + `pike provider list/login/test`, at roughly half the savings of L1a. |
| **2** | **L2a: Drop `--mode rpc` & `--mode json`** | Delete `RpcMode.{hpp,cpp}` (-1,318), `JsonEventStream.{hpp,cpp}` (-854), `ReactorLineWriter` in `HeadlessRuntime.hpp` (-155), and `--mode json` branch in `PrintMode.cpp` (-75). | **~2,400** | Enables removing `EncodeSessionEntryJson`/`EncodeSessionMessageJson` RPC-only hooks in `session` (`#62`) | Headless scripting uses `-p` text mode only; drops `pi`-compat JSONL RPC server and event stream. |
| *2b* | *L2b: Drop `--mode rpc`, keep minimal `snake_case` `--mode json` (alternative to L2a)* | Delete `RpcMode.{hpp,cpp}` (-1,318) and rewrite `JsonEventStream` to a ~250 LOC `snake_case` projection (-604). | *~1,920* | Smaller `session` impact | Preserves machine-readable JSONL streaming for `-p --mode json` while cutting RPC completely. |
| **3** | **L3: Cut `pike mcp` CLI + MCP-only `support` code** *(coord. with `#56`/`#60`)* | Delete `McpCommand.{hpp,cpp}` (-926). If `#60` removes MCP OAuth or full MCP: delete `Sha256.{hpp,cpp}` (-139). If `#60` removes full MCP: delete `ProcDriver` `stdin_pipe`/`WriteStdin`/`SetStdinWritableCallback`/`CloseStdin`/`WriteNoSigpipe` (-230). | **~1,065–1,295** | Full MCP stack lives in `tools`/`session` (audited in `#56`; do not double-count `McpCommand.cpp` 926 LOC!) | Users edit `mcp.json` directly (if stdio MCP stays) or MCP is gone entirely. Zero impact on built-in tools or inference. |
| **4** | **L5: Deepen & deduplicate `pike_ai` inference core** | Rewrite `OpenAiStreamDecoder.{hpp,cpp}` onto `StreamDecoderBase` (-480..540); collapse 4 adapter headers + Pimpl macro boilerplate into 1 factory (-200..250); slim `MockAdapter.cpp` capture & mock-model parser (-150..200); clean `AdapterCommon.cpp`/`Thinking.hpp` (-40). | **~870–1,030** | None (update unit tests targeting individual adapter headers / OpenRouter `reasoning_details`) | **Zero loss of 4-provider streaming capability.** Drops legacy camelCase OpenAI-compat cost aliases and OpenRouter `reasoning_details` chunk merging. |
| **5** | **L6: Deepen `pike_support` (ADR-0001 safe)** | Drop `PIKE_TRACE` recorder from `HttpClient.{hpp,cpp}` (-260) and merge private `CurlDriver.{hpp,cpp}` into `HttpClient.cpp` (-60); extract `CleanupChildHandles` + replace `OwnedPipe` with `UniqueFd` in `ProcDriver.cpp` (-125); drop unused `Task::WhenAllTupleAwaiter` + deduplicate `Task<T>`/`Task<void>` (-150); table-drive `ErrorCodeName`/`ErrorCodeFromName` + remove dead `kDatabaseError` + slim `ErrorBuilder` in `Result.{hpp,cpp}` (-175); simplify `FileUtils::MakeDirectories` + `PathUtils` (-100). | **~870** | None (keep `EventLoop`, `OffloadPool`, `ProcDriver`, `Task<T>`, `Result<T>` contracts intact) | Loses `PIKE_TRACE=<path>` automatic HTTP fixture recording (developers can capture with `curl` or a loopback proxy); zero impact on runtime behavior or ADR-0001/ADR-0011 invariants. |
| **6** | **L4: Cut `pike session` CLI + trim `CliApp` flags** | Delete `SessionCliCommand.{hpp,cpp}` (-172) and `ParseSessionSubcommand` in `CliApp.cpp` (-133); remove flags for cut features (`--mode rpc|json`, `--models`, `--refresh`, `--all`, `--tui-mode`, theme/template/tool-filter/session-fork flag bloat) and simplify conflict matrices (-450..600). | **~750–900** | Simplifies `SessionChannel::Options` (`#62`) and `TuiOptions` (`#59`) | Cleaner, smaller CLI (`pike [options] [prompt]`, `-p`, `--model`, `--thinking`, `--continue`/`--resume`/`--session`/`--no-session`, `--offline`, `--agent-dir`, `-h`/`-v`). |
| **7** | **L7: Minor `ImageUtils` & libc/libcrypto cleanups** | Trim BMP/APNG & `FormatImageReadNote` resize hint in `ImageUtils.cpp` (-60..80, coord. with `#61`); use `<fnmatch.h>` (-70) if globs survive L1; use `libcrypto` (-105) only if `Sha256` survives L3. | **~60–80** *(incremental over L1a+L3)* | Coord. with ADR-0009 (`#61`) | Minimal risk; avoids introducing any new build dependencies. |

---

## 6. Combined Budget Scenarios for `#63` & `#64`

| Scenario | Levers Selected | Audited Baseline | Est. Cut (`ai`+`cli`+`support`) | Resulting `ai`+`cli`+`support` LOC | Bonus Cross-Layer Ripple |
| :--- | :--- | ---: | ---: | ---: | ---: |
| **Conservative / Moderate** | L1b + L2b + L3 (stdio MCP, no `pike mcp`/OAuth) + L4 (partial) + L5 + L6 | 22,739 | **~7,300–8,200** (~34%) | **~14,500–15,400** | ~1,500 |
| **Aggressive (50% target-aligned)** | L1a + L2a + L3 (full MCP) + L4 (full) + L5 + L6 + L7 | 22,739 | **~11,000–11,400** (~49%) | **~11,300–11,800** | **~3,078** |

**Recommended starting position for `#63`:** Adopt the **Aggressive** package (`L1a + L2a + L3 + L4 + L5 + L6`), optionally stepping down to `L2b` (+480 LOC) only if an external harness strictly requires headless `--mode json` streaming. That brings `ai` + `cli` + `support` down to **~11.5k–12.0k LOC** while preserving all four native LLM wire protocols, ADR-0001's reactor/`Offload Pool`/`ProcDriver` architecture, interactive TUI + `-p` print mode, and ADR-0011 offline testing — and unlocks **~3.1k LOC** of additional ADR-0008 cuts in `frontend`, `config`, and `tui`.
