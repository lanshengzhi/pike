# L3a Architectural Audit: AI Layer (`include/pike/ai/`, `src/ai/`)

- **Ticket:** [#220](https://github.com/lanshengzhi/pike/issues/220) (Map [#217](https://github.com/lanshengzhi/pike/issues/217))
- **Snapshot:** `f00e9d0e` (`origin/main`)
- **ADRs cross-checked:** `ADR-0002`, `ADR-0008`, `ADR-0009`, `ADR-0015`
- **Terminology authority:** `GLOSSARY.md`
- **Mechanical rules:** `scripts/check_architecture_rules.py`, `cmake/ArchitectureBoundary.cmake`, `CMakeLists.txt`

## Executive Summary

Pike's `ai` layer is **12,610 LOC** across 15 files (9 public headers = 1,941 LOC, 1 private header = 258 LOC, 5 source files = 10,411 LOC — ~10.7k LOC in `src/ai/`). The layer achieves its core architectural goal: a single concrete `ModelRuntime` facade over four native wire protocols plus an internal `MockAdapter`, with a strictly `PRIVATE` link to `pike_config` enforced at both CMake and static-check level.

However, rapid feature growth around Codex OAuth, inline tool updates, multimodal/structured outputs, and offline-first probes has pushed both primary implementation files to the brink of their frozen ratchets (**`ProtocolAdapters.cpp` at 3,966 / 4,000 LOC** — 34 lines of headroom; **`ModelRuntime.cpp` at 2,882 / 2,900 LOC** — 18 lines of headroom), introduced a **real `P0` env-ratchet bypass** (10 `std::getenv` call sites conceal ~10+ distinct OAuth variables and arbitrary `api_key_env` reads), created **credential/error-redaction and metadata-provenance bugs**, and left **provider-specific quirks leaking through `InferenceRequest`, `ModelMessage`, `tools`, and `session`**.

### Severity Legend

- **`P0`** — Correctness, security/redaction, contract violation, or mechanical-ratchet bypass requiring fix before further feature growth.
- **`P1`** — Material architectural leak, monolith bottleneck, or duplicated logic causing divergence or regression risk.
- **`P2`** — Cleanup, stale assumption, dead/asymmetric code, or maintainability debt.
- **`Trade-off`** — Deliberate, defensible design choice documented with its cost and when to revisit.

### Finding Summary Table

| ID | Severity | Area | Finding | Primary Citation |
|----|----------|------|---------|------------------|
| F-01 | `P0` | Env ratchet / purity | `ReadEnvOrEmpty` and `ReadEnvNonEmpty` hide ~10+ OAuth env vars and arbitrary `api_key_env` reads behind 2 counted `getenv` sites | `src/ai/OAuthLogin.cpp:71-99`, `src/ai/ModelTypes.cpp:75-79` |
| F-02 | `P0` | Security / ADR-0009 | OAuth refresh failure leaks up to 256 B of raw upstream response body and lacks `expires_in` overflow check; `OAuthLogin.cpp` already has safe equivalents | `src/ai/ModelRuntime.cpp:117-166` vs `src/ai/OAuthLogin.cpp:106-127,290-339` |
| F-03 | `P0` | Provenance / Glossary | `kCodexFallback` compiles 11 hardcoded OpenAI model IDs into `CatalogEngine.cpp` and labels them `kDeclared`, contradicting `ProviderTypes.hpp:40` and `GLOSSARY.md` | `src/ai/CatalogEngine.cpp:899-943`, `include/pike/ai/ProviderTypes.hpp:40` |
| F-04 | `P1` | Monolith ratchet | `ProtocolAdapters.cpp` (3,966/4,000) and `ModelRuntime.cpp` (2,882/2,900) have only 34 and 18 lines of headroom left | `scripts/check_architecture_rules.py:59-61` |
| F-05 | `P1` | Metadata mismatch | Codex OAuth base URL override (`chatgpt.com/backend-api/codex`) lives only in `BuildProtocolAdapter`, so `ProviderStatus` / `ResolveWireInfo` report `api.openai.com` | `src/ai/ModelRuntime.cpp:1227-1231`, `src/ai/CatalogEngine.cpp:1103` |
| F-06 | `P1` | L1 initialization | 4 `ModelRuntime::Open` call sites + a 5th manual `RuntimeConfigFromSettings` + `FromConfig` path (`ProbeCommand`) duplicate env/mock/trust assembly | `src/frontend/SessionChannel.cpp:362`, `src/cli/ProviderCommand.cpp:80`, `src/cli/DaemonCommand.cpp:2545`, `src/cli/GenerateCommand.cpp:1264`, `src/cli/ProbeCommand.cpp:177,537-540` |
| F-07 | `P1` | Wire leak | `ToolSchema::openai_lark_grammar`, `tool_additions`/`tool_changes`/`tool_prefix_key`, `ProviderCompat`, and opaque `signature` strings leak vendor wire shapes across `ai`, `tools`, and `session` | `include/pike/ai/InferenceRequest.hpp:112-233`, `src/tools/ToolPipeline.cpp:63`, `src/session/PromptPrefix.cpp:740-758`, `src/session/ContextPipeline.cpp:574-584,710-714` |
| F-08 | `P1` | Auth divergence | `CatalogEngine::BuildCatalogRefreshRequest` duplicates Anthropic OAuth headers inconsistently (sends `oauth-2025-04-20` only; omits `claude-code-20250219`, `x-app`, `anthropic-dangerous-direct-browser-access`) | `src/ai/CatalogEngine.cpp:424-439` vs `src/ai/ProtocolAdapters.cpp:1626-1640` |
| F-09 | `P1` | Auth hazard | `ResolveProviderAuth` returns raw uncached `!command` string as `api_key` so sync listing shows "configured" | `src/ai/ModelTypes.cpp:576-586` |
| F-10 | `P1` | Duplication | Prefix splitting (`<provider>/<model>`) implemented in 5 separate places with diverging rules | `src/ai/ModelTypes.cpp:116`, `src/ai/ModelRuntime.cpp:361,1118,1278`, `src/ai/ProtocolAdapters.cpp:125` |
| F-11 | `P1` | Duplication | Model-family string heuristics scattered across 5 tables/functions in 3 files (`kFamilyHeuristics`, `InferProviderPresetFromModelId`, `IsAnthropicAdaptiveModel`, `UsesGoogleThinkingLevel`, `ResolveGeminiBudget`) | `src/ai/CatalogEngine.cpp:447`, `src/ai/ModelTypes.cpp:484`, `src/ai/ProtocolAdapters.cpp:1665,2892,2942` |
| F-12 | `P1` | Duplication | `OpenAiChatDecoder` does not inherit from `StreamDecoderBase`; duplicates buffering/error/emission/finalize plumbing | `src/ai/ProtocolAdapters.cpp:496,748,1170,1908,2617` |
| F-13 | `P1` | Error redaction | `ClassifyProviderError` appends up to 512 B of raw HTTP body when `err_msg` is empty | `src/ai/ProtocolAdapters.cpp:262-270` |
| F-14 | `P2` | Runtime churn | `RunStreamTask` resolves the route twice and allocates a fresh `StreamingProtocolAdapter` on every single `Stream()` call | `src/ai/ModelRuntime.cpp:1761-1778,1625-1639` |
| F-15 | `P2` | Implicit convention | `idle_timeout` in `BuildProtocolAdapter` is inverted (`config.idle_timeout > 0` passes `0` to adapter; `0` passes hardcoded `120'000` ms) | `src/ai/ModelRuntime.cpp:1244-1246` |
| F-16 | `P2` | Asymmetric preset | `github-copilot` is absent from `kProviderPresets` yet synthesized as a route with hardcoded URL inside `RuntimeConfigFromSettings` | `src/ai/ModelRuntime.cpp:303-317`, `src/ai/ModelTypes.cpp:27-37` |
| F-17 | `P2` | Brittle heuristic | `IsOpenAiCodexOAuthCredential` identifies Codex OAuth via negative URL substring + exact scope equality | `include/pike/ai/ProviderTypes.hpp:119-125` |
| F-18 | `P2` | Lock polling | `EnsureFreshOAuthTokenTask` busy-polls `AcquireExclusiveLock()` up to 200 × 25 ms (5 s) | `src/ai/ModelRuntime.cpp:1703-1721` |
| F-19 | `P2` | Cross-vendor bleed | `OpenAiChatDecoder` parses Anthropic (`cache_read_input_tokens`), OpenCode (`opencode.list_cost`), and OpenRouter (`is_byok`, `cost_details`) keys directly in one shared decoder | `src/ai/ProtocolAdapters.cpp:693-742,855-862` |
| F-20 | `P2` | Duplicated storage | `stored_oauth_credentials` tokens are copied into `stored_api_keys` in both `RuntimeConfigFromSettings` and `BuildCatalogConfig` | `src/ai/ModelRuntime.cpp:259-263,774-782` |
| F-21 | `P2` | Fragile guard / dead bits | `ProviderRouteConfig` stores both `protocol` and `protocol_name`; `TokenCost` carries legacy `total_from_provider` alongside `Source()`; `SleepOnLoopTask` uses `shared_ptr<bool> settled` | `include/pike/ai/ProviderTypes.hpp:143-147`, `include/pike/ai/StreamEvent.hpp:61-75`, `src/ai/ModelRuntime.cpp:1592-1607` |
| T-01 | `Trade-off` | Lifetime annotation | `PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST` exempts `ModelRuntime.hpp::RecordedRequests` (lines 328, 355) to avoid `-Wdangling-gsl` false positives on prvalue `InferenceView` handles | `include/pike/ai/ModelRuntime.hpp:328,355`, `scripts/check_architecture_rules.py:48-51` |
| T-02 | `Trade-off` | Link boundary | `pike_ai` links `pike_config` strictly `PRIVATE`, using forward declarations in `ModelRuntime.hpp` for `Settings`/`ProviderCredential` | `CMakeLists.txt:213-216`, `include/pike/ai/ModelRuntime.hpp:30-33,192-194` |
| T-03 | `Trade-off` | Internal mock | `MockAdapter` is mounted inside `ModelRuntime` via `CreateMock` / `MockScriptFromEnv` rather than a virtual outer test double or HTTP mock server | `include/pike/ai/ModelRuntime.hpp:495`, `src/ai/ProtocolAdapters.cpp:3551-3766` |
| T-04 | `Trade-off` | Freeform grammar | `codemode` uses Lark freeform `custom` tools strictly on OpenAI Responses/Codex with no fallback retry (`ADR-0002`) | `docs/adr/0002-codemode-parity-boundaries.md`, `src/ai/ProtocolAdapters.cpp:2436-2447` |
| T-05 | `Trade-off` | Sync-only `Open()` | `ModelRuntime::Open` is synchronous (blocking disk reads of `config.json`, `0600` creds, and catalog cache) while refresh/probe/stream are coroutine `Task`s | `include/pike/ai/ModelRuntime.hpp:485-491`, `src/ai/ModelRuntime.cpp:2476-2505` |

---

## 1. Design Intent & Module Map

Per `GLOSSARY.md`, `pike_ai` exists to isolate model inference, provider discovery, credential precedence (`ADR-0015`), and deterministic offline mocking behind **one concrete deep module (`ModelRuntime`)** with an internal **Provider Adapter** streaming seam. Higher layers (`tools`, `session`, `frontend`, `cli`, `tui`) never talk to HTTP/SSE or vendor wire JSON directly.

### Complete File Inventory (15 Files, 12,610 LOC)

#### Public Headers (`include/pike/ai/` — 9 files, 1,941 LOC)

| File | LOC | Responsibility & Key Types |
|------|----:|----------------------------|
| `ModelRuntime.hpp` | 526 | Concrete facade owning `InferenceView` / `ConstInferenceView`, `CatalogView` / `ConstCatalogView`, `ProviderAdminView`; `RuntimeConfig`, `OpenOptions`, `MockTurn`, `MockScript`, `MockScriptFromEnv()`, `RuntimeConfigFromSettings()`, `CatalogSubscription`, `ProbeTarget`, `AddProviderRequest`, `ReloadReport`. Uses Pimpl (`struct Impl;`, line 324). |
| `ProviderTypes.hpp` | 331 | `ProviderProtocol`, `ProviderPreset`, `ProviderUrlCheck`, `ValidateProviderName`, `ValidateEnvVarName`, `ValidateAndNormalizeUrl`, `InferDefaultProtocol`, `InferProviderPresetFromModelId`, `OAuthCredentialData`, `IsOpenAiCodexOAuthCredential`, `IsAnthropicOAuthToken`, `DefaultPromptCacheScope`, `ProviderRouteConfig`, `ProviderAuthMode`, `ProviderAuthSource`, `ProviderAuthResolution`, `ResolveProviderAuth`, `DeclaredModelEntry`, `ProviderStatus`, `ProviderWireInfo`, `ModelCyclePlan`, `CacheLoadReport`, `CatalogRefreshOptions`/`Report`. |
| `InferenceRequest.hpp` | 240 | `CacheRetention`, `PromptCacheScope`, `CachePlan` (lines 84–97), `SamplingParameters`, `ToolUpdateMode`, `ProviderCompat`, `MergeProviderCompat`, `ToolSchema` (including `openai_lark_grammar`), `OutputSchema`, `InferenceRequest` (`system_suffix`, `input_tokens_estimate`, `tool_additions`, `tool_prefix_key`, `initial_tools`, `tool_changes`, `thinking`, `thinking_budgets`, `session_id`, `cache`, `context_window`, `max_output_tokens`, `compat`, `output_schema`). |
| `ModelInfo.hpp` | 215 | `ModelKind`, `InputModality` (`kText`, `kImage`, `kDocument`), `ModelPricing` (incl. `cache_write_1h_per_million`), `PromptCacheMetadata`, `MetadataProvenance` (`kUnknown`/`kDeclared`/`kDiscovered`/`kCached`/`kHeuristic`), `ModelInfo` (per-field provenance + `ClampThinking`). |
| `Thinking.hpp` | 186 | `ThinkingLevel` (`kOff`..`kMax`), `ai_detail::EqualsIgnoreCase`, `ParseThinkingLevel`, `ThinkingLevelsUpTo`, `ClampThinkingLevel`, `ThinkingBudgets`, `MergeThinkingBudgets`. |
| `StreamEvent.hpp` | 174 | Normalized stream variants: `TextDelta`, `TextSignature`, `ReasoningDelta`, `ThinkingSignature`, `ToolCallDelta`, `ToolCall`, `TokenUsage` (with `cache_write_1h`, `reasoning`, `Accumulate`), `CostSource`, `TokenCost`, `FinishReason`, `StreamFinished`, `StreamEvent`. |
| `OAuthLogin.hpp` | 118 | `OAuthFlowKind`, `BuiltinOAuthProviderInfo`, `BuiltinOAuthProviders()`, `FindBuiltinOAuthProvider()`, `SupportsBuiltinOAuth()`, `OAuthLoginOptions`, `OAuthLoginOutcome`, `OAuthLoginCallbacks`, `OAuthLoginSession` (EventLoop-driven Pimpl controller). |
| `ModelMessage.hpp` | 82 | `MessageRole`, `TextBlock` (with `signature`), `ImageBlock`, `DocumentBlock` (`application/pdf`), `ThinkingBlock` (with `signature`), `ToolUseBlock` (with `item_id`), `ContentBlock`, `AssistantBlock`, `ModelMessage`. |
| `ModelResolver.hpp` | 69 | `ScopedModel`, `CliModelResolution`, `ModelScopeResolution`, `ResolveCliModel`, `ResolveModelScope`, `FuzzyFilterModels`, `AvailableThinkingLevels`, `FormatTokenCount`. |

#### Private Header & Implementation (`src/ai/` — 6 files, 10,669 LOC)

| File | LOC | Budget | Headroom | Responsibilities |
|------|----:|-------:|---------:|------------------|
| `AiInternal.hpp` | 258 | 2,000 | — | `ProtocolSpec` table (`kProtocolSpecs`, lines 49–69), `BuildEndpointUrl`, `InternalProviderAdapter`, `ProtocolAdapterConfig`, `CreateProtocolAdapter`, `InternalMockAdapter`, `CreateInternalMockAdapter`, `ParsedCatalogEntry`, `CatalogEngine`. |
| `ProtocolAdapters.cpp` | **3,966** | 4,000 | **34** | Shared JSON helpers, error classifier, pricing fallback, `ActiveHttpStreams`, `StreamDecoderBase`, `StreamingProtocolAdapter<Traits>`, `ParseUsageCost`, 4 protocol encoders + decoders (Anthropic, OpenAI Responses, Gemini, OpenAI Chat Completions), `InternalMockAdapterImpl`, `WriteRequestCapture`, `MockTurn` builders, `MockScriptFromEnv`. |
| `ModelRuntime.cpp` | **2,882** | 2,900 | **18** | Settings-to-`RuntimeConfig` conversion, disk loading, `PersistAdd`/`Login`/`LoginOAuth`/`Remove`, `CatalogSubscription`, `ModelRuntime::Impl` (route resolution, compat merging, adapter construction, model selection/cycling, pub/sub), OAuth refresh + `flock` polling, `!command` warming, `RunStreamTask` idle timer, `RunRefreshTask`, `RunProbeTask`, `RunPrepareForExecutionTask`, `RunReloadTask`, public view method forwarding. |
| `OAuthLogin.cpp` | 1,465 | 2,000 | 535 | Built-in OAuth table (4 providers), env overrides, PKCE loopback HTTP server, manual input parser, JWT `chatgpt_account_id` extractor, Anthropic JSON / OpenAI form token exchange, OpenRouter PKCE key exchange, OpenAI Codex device code flow, RFC 8628 device code flow (GitHub Copilot), `xdg-open` launcher. |
| `CatalogEngine.cpp` | 1,264 | 2,000 | 736 | Disk cache wire codec (`CatalogCacheWire` v1, 32 MiB cap), `/models` response parser (OpenAI/OpenRouter/Gemini/Anthropic shapes, 8 MiB cap), `BuildCatalogRefreshRequest`, 28-entry `kFamilyHeuristics` table, 4-tier provenance merger (`ResolveModelFromTiers`), `kCodexFallback` hardcoded list, parallel ETag `304` refresh state machine. |
| `ModelTypes.cpp` | 834 | 2,000 | 1,166 | `kProviderPresets` (4 vendors), `kProtocols` mapping, URL/name/env validation, `InferDefaultProtocol`, `InferProviderPresetFromModelId`, `IsLoopbackUrl`, `HasExplicitAuthHeader`, `ResolveProviderAuth` (`ADR-0015` order), `ResolveCliModel`, `ResolveModelScope` (glob matcher), `FuzzyFilterModels`, `AvailableThinkingLevels`, `FormatTokenCount`. |

### Core Conceptual Flow (`CachePlan`, `ModelCatalog`, `ModelResolver`, `MockAdapter`)

- **`CachePlan` (`InferenceRequest.hpp:84-97`):** Computed by `session`'s `ContextCompiler` (`src/session/ContextPipeline.cpp:699-721`), carrying `retention` (`none`/`short`/`long`), `cache_system`, `cache_tools`, `message_breakpoints`, `routing_key`, and `scope_override`. Adapters project this onto Anthropic `cache_control` (respecting the 4-breakpoint budget including `system_suffix` at `ProtocolAdapters.cpp:1649-1663`), OpenAI Responses `prompt_cache_key` + `prompt_cache_retention: "24h"` (`ProtocolAdapters.cpp:2398-2406`), and OpenAI Chat Completions (either `prompt_cache_key` or Anthropic-style `cache_control` when `compat.cache_control_format == "anthropic"` at `ProtocolAdapters.cpp:3335-3339,3375-3379`).
- **`ModelCatalog` (`CatalogEngine.cpp`):** Four-tier assembly: **declared** (`config.json` `models[]`) > **discovered** (live `/models`) / **cached** (`model-catalog-cache.json`) > **heuristic** (`kFamilyHeuristics`) > **unknown** — except pricing, which is explicitly never heuristic (`CatalogEngine.cpp:544-550`), and Codex OAuth, which injects compiled-in `kCodexFallback` marked `kDeclared` (F-03).
- **`ModelResolver` (`ModelResolver.hpp`, `ModelTypes.cpp:671-834`):** Pure stateless matching (`ResolveCliModel`, `ResolveModelScope`, `FuzzyFilterModels`). Note that `ModelRuntime::Impl::ResolveSelection` (`ModelRuntime.cpp:1388-1457`) wraps `ResolveCliModel` with a second fallback to `ResolveRouteExplicit` so uncataloged model IDs on ready providers still route.
- **`MockAdapter` (`ProtocolAdapters.cpp:3551-3766`):** In-process `InternalMockAdapter` supporting scripted `MockTurn` sequences, byte-at-a-time `OpenAiChatDecoder` SSE replay (`ProtocolAdapters.cpp:3702-3720`), `MockStreamHook` async suspension/cancellation, `PIKE_MOCK_CAPTURE_DIR` JSON dumps, and `RecordedRequests()` inspection.

---

## 2. Boundary Trade-offs & Leaks

### 2.1 Why 4 L1 Call Sites Manually Call `ModelRuntime::Open` (Plus a 5th Bypass) — `P1` (F-06)

There is no single session/app host factory that owns `HttpClient` + `OpenOptions` + `ModelRuntime`, because each L1 entrypoint has a different lifetime, trust posture, and tracing requirement:

| Call Site | Location | `HttpClient` Ownership | `project_trusted` | `allow_env_mock` | Why Separate |
|-----------|----------|------------------------|-------------------|------------------|--------------|
| `SessionChannel::Open` | `src/frontend/SessionChannel.cpp:362` | Shared or owned (`HttpClient::Create`) | `initial_resources.trust.trusted` | `true` | Runs `PrepareForExecution` and passes runtime into `SessionCoordinator`. |
| `CliModelRuntime::Open` (`ProviderCommand`) | `src/cli/ProviderCommand.cpp:80` (used at lines 366, 388, 528, 788, 1152, 1464) | Always owns fresh `EventLoop` + `HttpClient::CreateUntraced` | Default (`std::nullopt`) | `false` | Admin subcommands (`add`/`login`/`remove`/`probe`/`list`) need untraced HTTP and no session/resource loader; cannot use `mock`. |
| `DaemonCommand::EnsureSharedModelRuntime` | `src/cli/DaemonCommand.cpp:2545` | Daemon-owned `shared_http` | `false` | `true` | Long-lived workspace-free runtime shared by `daemon_probe` and `daemon_generate_text` (`ADR-0008`, `ADR-0009`). |
| `GenerateCommand` | `src/cli/GenerateCommand.cpp:1264` | Shared or owned (`HttpClient::Create`) | `false` | `options.allow_env_mock` | Standalone `pike generate --json` bypasses `SessionChannel` to avoid session/JSONL allocation (`ADR-0009`). |
| **`ProbeCommand::OpenProbeRuntime` (5th path, bypasses `Open`)** | `src/cli/ProbeCommand.cpp:177,537-540` | Passed in | `false` | Via own `IsMockEnvProvider()` | Calls `RuntimeConfigFromSettings` + `MockScriptFromEnv` + `CreateMock` / `FromConfig` directly, re-implementing `PIKE_PROVIDER` and `PIKE_OFFLINE` env handling (`ProbeCommand.cpp:84,89,181`). |

**Root cause:** `ModelRuntime::Open` conflates **disk discovery**, **process-env reading** (`PIKE_PROVIDER`, `PIKE_OFFLINE`, `PIKE_MOCK_*`), **project trust resolution**, and **catalog cache loading** into one synchronous constructor (`T-05`). Because `Open` reads disk and env directly instead of accepting a pure resolved `RuntimeConfig` from a shared `config`/bootstrap helper, `ProbeCommand` bypassed it while the other 4 sites each repeat `OpenOptions` boilerplate.

### 2.2 `PRIVATE pike_config` Boundary Enforcement — `Trade-off` (T-02) with Minor Leaks

- **Enforced cleanly at build & lint level:**
  - `CMakeLists.txt:213-216` links `pike_config` as `PRIVATE`.
  - `cmake/ArchitectureBoundary.cmake:127-133` verifies the link interface is `$<LINK_ONLY:pike_config>`.
  - `scripts/check_architecture_rules.py:44,507` forbids `include/pike/ai/*.hpp` from including any `pike/config/*` header.
  - Confirmed via grep: **zero** `#include "pike/config/` lines in `include/pike/ai/`. Only `src/ai/ModelRuntime.cpp:5-8` (`AgentPaths.hpp`, `ProjectTrust.hpp`, `ProviderCredentialStore.hpp`, `Settings.hpp`) and `src/ai/ModelTypes.cpp:3` (`ProviderCredentialStore.hpp`) include `pike/config/*`.
- **Where config/credential concerns still leak:**
  1. `ModelRuntime.hpp:30-33,192-194` forward-declares `pike::config::Settings` and `pike::config::ProviderCredential` and exports `RuntimeConfigFromSettings(...)` in the public `ai` header — forcing callers (`ProbeCommand.cpp:177`) to depend on the `config`→`ai` translation contract even though `pike_ai` hides `pike_config` from its link interface.
  2. `ModelRuntime.cpp:498-698` (`PersistAddProvider`, `PersistLoginProvider`, `PersistLoginOAuthProvider`, `PersistRemoveProvider`) performs transactional mutations of `config.json` and `provider-credentials.json` with manual rollback — config/store orchestration living inside the AI runtime layer rather than `pike_config`.
  3. `ModelTypes.cpp:576-586` (`ResolveProviderAuth`) calls `pike::config::LookupCachedConfigCommand` and `ResolveConfigValue`, coupling a pure credential-resolution helper to `pike_config`'s process-global command cache. Worse, uncached `!command` strings return the raw literal `!command` as `api_key` (**F-09**, `P1`). Any future caller using `ResolveProviderAuth` without first calling `WarmRouteConfigCommandsTask` would transmit `!command` as an HTTP secret.
  4. `ModelRuntime.cpp:259-263,774-782` duplicates `stored_oauth_credentials` tokens into `stored_api_keys` (**F-20**, `P2`), blurring the distinction between static API keys and rotatable OAuth bearer credentials.

### 2.3 Provider-Specific Quirks Leaking Across Layers — `P1` (F-07)

Even though `GLOSSARY.md` defines `InferenceRequest` as *"standardized, product-neutral"*, multiple vendor-specific wire mechanics leak out of `ProtocolAdapters.cpp`:

| Leak | Where Declared | Where It Bleeds Out | Assessment |
|------|---------------|---------------------|------------|
| `ToolSchema::openai_lark_grammar` | `include/pike/ai/InferenceRequest.hpp:170` | `src/tools/ToolPipeline.cpp:63` sets it; `src/session/ContextPipeline.cpp:574,583-584` hashes it; `src/session/SessionCodec.cpp:133` persists it in JSONL | `T-04` (`ADR-0002` intentional choice) for Responses/Codex, but naming it `openai_lark_grammar` hard-couples `tools` and `session` to one vendor's grammar syntax instead of a generic `freeform_grammar { syntax, definition }`. |
| `tool_additions`, `tool_prefix_key`, `initial_tools`, `tool_changes`, `ToolUpdateMode` | `include/pike/ai/InferenceRequest.hpp:112,208-222` | `src/session/PromptPrefix.cpp:740-758`, `src/session/ContextPipeline.cpp:710-714`, `src/config/Settings.hpp:76` | `session` maintains parallel `tool_additions` (OpenAI Responses `tool_search_call`/`additional_tools`) and `tool_changes` (Anthropic `inline-tools-2026-09-15` beta with `__pike_deferred_placeholder__` at `ProtocolAdapters.cpp:1770-1778`) representations. |
| `ProviderCompat` stringly-typed flags | `include/pike/ai/InferenceRequest.hpp:113-131` | `max_tokens_field`, `thinking_format` (`"openai"`/`"openrouter"`/`"deepseek"`/`"qwen"`/`"zai"`/`"none"`), `cache_control_format` (`"none"`/`"anthropic"`), `force_adaptive_thinking` | Every new gateway quirk adds another field to `InferenceRequest`, `config::Settings`, `SessionCodec`, and `ModelRuntime`. |
| Opaque vendor `signature` / `item_id` formats | `include/pike/ai/ModelMessage.hpp:25,46,54` | `ProtocolAdapters.cpp:1113,1327,1395,2130-2142,2170-2177,2203-2204,2216-2224` | Magic prefix encodings (`"redacted_thinking:"`, `"rs_<id>|<encrypted>"`, `"msg_<id>|commentary"`, `"fc_*"`, `"ctc_*"`) are serialized as strings into `StreamEvent`/`ModelMessage` and replayed verbatim by `session` without structured tags. |
| `InferenceRequest::system_suffix` | `include/pike/ai/InferenceRequest.hpp:191-196` | Documented per-provider placement (Anthropic trailing system block, Responses developer item, Gemini/Chat leading user turn) | Clean trade-off to keep `(system, tools)` prefix byte-identical across working directories. |
| `OpenAiChatDecoder` cross-vendor usage parsing | `src/ai/ProtocolAdapters.cpp:693-742,855-862` | Inside OpenAI Chat Completions decoder | Parses Anthropic `cache_read_input_tokens`/`ephemeral_1h_input_tokens`, OpenRouter `is_byok`/`cost_details`, and OpenCode Go/Zen `opencode.list_cost` (**F-19**, `P2`). |

---

## 3. Hardcoding & Implicit Conventions

### 3.1 Complete Audit of All 10 `ENV_READ_BUDGETS` `getenv` Sites in `src/ai/` — `P0` (F-01)

`scripts/check_architecture_rules.py:87-96` intends for Headless Core to receive settings from `pike_config` or callers, ratcheting direct `getenv` calls. In practice, **2 of the 10 sites are generic wrapper functions that bypass the ratchet count**:

| # | File & Line | Actual `getenv` Arg | Budget | Env Variables Actually Read |
|---|-------------|---------------------|-------:|-----------------------------|
| 1 | `src/ai/ModelRuntime.cpp:169` | `"PIKE_OFFLINE"` | 3 | `PIKE_OFFLINE` (truthy: `1`/`true`/`yes`/`on`) |
| 2 | `src/ai/ModelRuntime.cpp:421` | `"PIKE_PROVIDER"` | 3 | `PIKE_PROVIDER` (ignores `"mock"` during disk load) |
| 3 | `src/ai/ModelRuntime.cpp:2486` | `"PIKE_PROVIDER"` | 3 | `PIKE_PROVIDER` (checks `== "mock"` when `allow_env_mock`) |
| 4 | `src/ai/ModelTypes.cpp:77` | `name` (param!) | 1 | **Bypass:** `ReadEnvNonEmpty(const char*)` reads any `route.api_key_env` plus preset keys (`ANTHROPIC_API_KEY`, `OPENAI_API_KEY`, `GEMINI_API_KEY`, `GOOGLE_API_KEY`, `OPENROUTER_API_KEY`) at lines 621, 630 |
| 5 | `src/ai/OAuthLogin.cpp:73` | `name` (param!) | 1 | **Bypass:** `ReadEnvOrEmpty(const char*)` reads **10 distinct env vars** via `EnvTruthy`/`PickOverride`/`PickPortOverride`: `PIKE_OAUTH_NO_BROWSER` (612), `DISPLAY` (613), `WAYLAND_DISPLAY` (614), `PIKE_OAUTH_CLIENT_ID` (923, 1075, 1342), `PIKE_OAUTH_SCOPE` (925, 1076, 1343), `PIKE_OAUTH_DEVICE_CODE_URL` (927, 1077), `PIKE_OAUTH_TOKEN_URL` (931, 1080, 1281, 1316, 1340), `PIKE_OAUTH_CALLBACK_HOST` (1256), `PIKE_OAUTH_AUTHORIZE_URL` (1279, 1337), `PIKE_OAUTH_CALLBACK_PORT` (1298, 1344) |
| 6 | `src/ai/ProtocolAdapters.cpp:3556` | `"PIKE_MOCK_CAPTURE_DIR"` | 5 | `PIKE_MOCK_CAPTURE_DIR` |
| 7 | `src/ai/ProtocolAdapters.cpp:3907` | `"PIKE_MOCK_MODELS"` | 5 | `PIKE_MOCK_MODELS` |
| 8 | `src/ai/ProtocolAdapters.cpp:3913` | `"PIKE_MOCK_ERROR"` | 5 | `PIKE_MOCK_ERROR` |
| 9 | `src/ai/ProtocolAdapters.cpp:3930` | `"PIKE_MOCK_SSE_DIR"` | 5 | `PIKE_MOCK_SSE_DIR` |
| 10 | `src/ai/ProtocolAdapters.cpp:3931` | `"PIKE_MOCK_SSE"` | 5 | `PIKE_MOCK_SSE` |

**Impact:** The ratchet reports `10` reads in `src/ai/`, while actual process-env dependency is **~20+ named and dynamic variables** (plus duplicates of `PIKE_PROVIDER` and `PIKE_OFFLINE` in `ProbeCommand.cpp:84,89,181`, `ProviderCommand.cpp:1473`, `DaemonCommand.cpp:3964`, `main.cpp:135,160`).

### 3.2 Hardcoded Vendor Presets, Endpoints, OAuth Constants & Model IDs

- **Provider presets (`src/ai/ModelTypes.cpp:27-37`):** 4 entries (`anthropic`, `openai`, `gemini`, `openrouter`), zero model IDs — matches `GLOSSARY.md`.
- **Protocol spec table (`src/ai/AiInternal.hpp:49-69`):** Duplicates base URLs (`api.anthropic.com`, `api.openai.com`, `generativelanguage.googleapis.com`, `openrouter.ai/api/v1`), API versions (`anthropic-version: 2023-06-01`), auth header styles, and missing-key hint strings.
- **Hidden `github-copilot` route (`src/ai/ModelRuntime.cpp:303-317`):** Hardcodes `https://api.individual.githubcopilot.com` when OAuth creds exist, absent from `kProviderPresets` (**F-16**, `P2`).
- **Hidden Codex OAuth endpoint (`src/ai/ModelRuntime.cpp:1227-1231`):** Hardcodes `https://chatgpt.com/backend-api/codex` inside `BuildProtocolAdapter` (**F-05**, `P1`).
- **Hardcoded Codex model catalog (`src/ai/CatalogEngine.cpp:899-943`):** 11 compiled-in model entries (`gpt-5.6-luna`, `gpt-5.6-sol`, `gpt-5.6-terra`, `gpt-6-astra`, `gpt-6-luna`, `gpt-6-sol`, `gpt-6.1-sol`, `gpt-6.1-terra`, `gpt-6.3-astra`, `gpt-6.2-astra`, `gpt-6.2-sol`) stamped as `MetadataProvenance::kDeclared` (**F-03**, `P0`).
- **OAuth endpoints, client IDs, scopes, and ports (`src/ai/OAuthLogin.cpp:344-368,923-935,1248-1285`):** Anthropic (`claude.ai/oauth/authorize`, `platform.claude.com/v1/oauth/token`, port `53692`, public client ID `9d1c250a-...`), OpenAI (`auth.openai.com/oauth/*`, `/api/accounts/deviceauth/usercode`, port `1455`, public client ID `app_EMoamEEZ73f0CkXaXp7hrann`), OpenRouter (`openrouter.ai/auth`, `openrouter.ai/api/v1/auth/keys`), GitHub Copilot (`github.com/login/device/code`, client ID `Iv1.b507a08c87ecfe98`, scope `read:user`). Note: public native PKCE client IDs are normal OAuth2 practice, though duplicating OpenAI's URL/client ID/scope across `GetPkceProviderDefaults` (line 356) and `StartOpenAiDeviceCodeFlow` (line 923) creates drift risk.
- **Beta headers & wire literals:** `anthropic-beta` strings (`claude-code-20250219`, `oauth-2025-04-20`, `extended-cache-ttl-2025-04-11`, `inline-tools-2026-09-15`) at `ProtocolAdapters.cpp:1633-1641` (and partial copy at `CatalogEngine.cpp:436-439`); `originator: pike` and `OpenAI-Beta: responses=experimental` at `ProtocolAdapters.cpp:2344-2346` and `OAuthLogin.cpp:1388`.

### 3.3 Scattered Model-Family String Matching — `P1` (F-11)

Five independent string-matching heuristics inspect model IDs across 3 files:

1. `CatalogEngine.cpp:447-481` — `kFamilyHeuristics` (28 prefix rules: `claude-*`, `gpt-5`/`4.1`/`4o`, `o1`/`o3`/`o4`, `gemini-4`/`3`/`2.5`/`2.0`, `gemma-4`/`gemma4`, `deepseek-r1`, `qwq`).
2. `ModelTypes.cpp:484-500` — `InferProviderPresetFromModelId` (`claude-`, `gpt-`, `o1`/`o3`/`o4`, `codex-`, `gemini-`).
3. `ProtocolAdapters.cpp:1665-1710` — `IsAnthropicAdaptiveModel` (parses major/minor version to detect Claude 4.6+ and 5+, skipping 8-digit release dates).
4. `ProtocolAdapters.cpp:2892-2918` — `UsesGoogleThinkingLevel` (`gemini-flash-latest`, `gemini-flash-lite-latest`, `gemma-4`/`gemma4`, Gemini major ≥ 4, Gemini 3.x pro/flash).
5. `ProtocolAdapters.cpp:2942-3015` — `ResolveGeminiBudget` (substring match on `2.5-pro`, `2.5-flash-lite`, `2.5-flash` with hardcoded token tables).

Also note the brittle identity check `IsOpenAiCodexOAuthCredential` (`ProviderTypes.hpp:119-125`), which infers Codex subscription mode via negative substring match on `token_endpoint` (`"/api/accounts/oauth/token"` absent) and exact `scope == "openid profile email offline_access"` (**F-17**, `P2`).

### 3.4 Timeouts, Buffers, & Retry/Lock Assumptions

| Constant / Behavior | Value | Location | Notes |
|---------------------|-------|----------|-------|
| `RuntimeConfig::kDefaultCacheTtl` | `3600 s` | `ModelRuntime.hpp:154`, duplicated at `AiInternal.hpp:163` | 1 hour catalog cache TTL. |
| `connect_timeout` / `total_timeout` | `10 s` / `300 s` | `ModelRuntime.hpp:184-185`, `AiInternal.hpp:133-134` | Streaming HTTP defaults. |
| `idle_timeout` inversion | `0` ↔ `120 s` | `ModelRuntime.cpp:1244-1246` | When `RuntimeConfig.idle_timeout > 0`, `ModelRuntime` runs its own `ScopedLoopTimer` and passes `0` to the adapter; when `0`, the adapter gets hardcoded `120'000 ms` (**F-15**, `P2`). |
| Catalog refresh timeouts | `1,500 ms` / `10,000 ms` | `CatalogEngine.cpp:123-124` | Cold probe default also `1,500 ms` (`ModelRuntime.hpp:216`). |
| Cache / response size caps | `32 MiB` / `8 MiB` / `1 MiB` | `CatalogEngine.cpp:121-122`, `ModelRuntime.cpp:1664`, `OAuthLogin.cpp:43` | `kMaxOAuthRespBytes` (1 MiB) duplicated between `ModelRuntime.cpp` and `OAuthLogin.cpp`. |
| HTTP error body capture | `16,384 B` (truncate msg to `512 B`) | `ProtocolAdapters.cpp:427,267` | Leaks raw body when JSON `error.message` absent (**F-13**, `P1`). |
| OAuth refresh skew & lock polling | `300 s` skew; `200 × 25 ms = 5 s` | `ModelRuntime.cpp:1816`, `ModelRuntime.cpp:1703-1721` | Fixed busy-poll loop on `flock` contention (**F-18**, `P2`). |
| OAuth HTTP timeout / device timeout | `35 s` / `15 min` | `OAuthLogin.cpp:44-46` | `ModelRuntime.cpp:89-90` uses `10 s / 30 s` for refresh. |
| Anthropic `ResolveAnthropicOutputLimit` | `8192` / `4096` / `32768` / `1024` / `15%` | `ProtocolAdapters.cpp:1540-1565` | Mirrors Pi's `clampMaxTokensToContext` heuristic. |

---

## 4. Dirty Code & Monolith Split Seams

### 4.1 Dissecting `ProtocolAdapters.cpp` (3,966 LOC — 34 lines below cap)

Natural section boundaries already exist in the file (`grep -n "^// ---- "`):

| Line Range | LOC | Current Responsibility | Recommended Split File |
|------------|----:|------------------------|------------------------|
| 1–205 | 205 | `ReasoningDetail` codec + JSON view/writer helpers | `src/ai/WireCommon.hpp` / `.cpp` |
| 206–648 | 443 | Error classification, `ApplyPricingFallback`, `ActiveHttpStreams`, `StreamDecoderBase`, `StreamingProtocolAdapter<Traits>` | `src/ai/StreamingTransport.hpp` / `.cpp` |
| 649–745 | 97 | `ParseCostObject` + `ParseUsageCost` | `src/ai/UsageCostParser.hpp` / `.cpp` |
| 746–1,110 | 365 | `OpenAiChatDecoder` | `src/ai/OpenAiChatAdapter.cpp` |
| 1,111–1,818 | 708 | Anthropic Messages encoder + decoder + adaptive/output-limit helpers | `src/ai/AnthropicAdapter.cpp` |
| 1,819–2,573 | 755 | OpenAI Responses encoder + decoder + custom tool/incremental tool helpers | `src/ai/OpenAiResponsesAdapter.cpp` |
| 2,574–3,114 | 541 | Gemini GenerateContent encoder + decoder + thinking budget helpers | `src/ai/GeminiAdapter.cpp` |
| 3,115–3,417 | 303 | OpenAI Chat Completions encoder | `src/ai/OpenAiChatAdapter.cpp` (merged with decoder → ~668 LOC) |
| 3,418–3,966 | 549 | `InternalMockAdapterImpl`, `WriteRequestCapture`, `MockTurn`, `MockScriptFromEnv` | `src/ai/MockAdapter.cpp` |

Every single resulting file would be **300–760 LOC** — well under `MAX_FILE_LINES = 2000` and aligned to one wire protocol or concern.

### 4.2 Dissecting `ModelRuntime.cpp` (2,882 LOC — 18 lines below cap)

| Line Range | LOC | Current Responsibility | Recommended Split File |
|------------|----:|------------------------|------------------------|
| 44–166 | 123 | OAuth credential conversion + refresh HTTP request/response | Merge into `src/ai/OAuthRefresh.cpp` (shared with `OAuthLogin.cpp` token exchange/parser) |
| 168–335 | 168 | `RuntimeConfigFromSettings` + `IsOfflineEnv` + config converters | `src/ai/RuntimeConfigLoader.cpp` |
| 337–700 | 364 | Disk dir/trust loading + `PersistAdd`/`Login`/`LoginOAuth`/`Remove` | `src/ai/ProviderPersistence.cpp` (or lift pure store/patch ops into `pike_config`) |
| 702–1,515 | 814 | `CatalogSubscription` + `ModelRuntime::Impl` (routing, compat, adapter factory, selection, cycling) | `src/ai/ModelRuntime.cpp` (core runtime + view forwarding, ~1,100 LOC) |
| 1,517–2,470 | 954 | Async tasks (`SleepOnLoopTask`, `RotateOAuthTokenTask`, `EnsureFreshOAuthTokenTask`, `WarmRouteConfigCommandsTask`, `RunStreamTask`, `RunRefreshTask`, `RunProbeTask`, `RunPrepareForExecutionTask`, `RunReloadTask`) | `src/ai/OAuthRefresh.cpp` (~350 LOC) + `src/ai/RuntimeTasks.cpp` (~600 LOC) |
| 2,472–2,882 | 411 | Public `ModelRuntime` factories & facet views | Stays in `src/ai/ModelRuntime.cpp` |

### 4.3 Duplicated Logic & Divergences Found

1. **OAuth token exchange vs refresh (`P0`, F-02):**
   - `OAuthLogin.cpp:290-339` (`ParseTokenEndpointJson`) checks `std::isfinite(*exp_in)` and integer overflow (`exp_seconds <= INT64_MAX - now`) and sanitizes error bodies via `SafeOAuthErrorCode`.
   - `ModelRuntime.cpp:117-166` (`ParseOAuthRefreshResponse`) uses `GetInt64("expires_in")` without overflow protection and copies up to 256 bytes of raw `resp.body` into the error message.
   - `OAuthLogin.cpp:370-405` (`BuildPkceTokenExchangeRequest`) and `ModelRuntime.cpp:81-115` (`BuildOAuthRefreshHttpRequest`) duplicate Anthropic-JSON vs form-encoded POST construction.
2. **Anthropic OAuth beta headers (`P1`, F-08):**
   - `ProtocolAdapters.cpp:1626-1641` sends `anthropic-beta: claude-code-20250219,oauth-2025-04-20`, `anthropic-dangerous-direct-browser-access: true`, `x-app: cli`.
   - `CatalogEngine.cpp:424-439` sends only `anthropic-beta: oauth-2025-04-20`.
3. **Stream decoder base class (`P1`, F-12):**
   - `AnthropicDecoder`, `OpenAiResponsesDecoder`, and `GeminiDecoder` inherit from `StreamDecoderBase` (`ProtocolAdapters.cpp:496`).
   - `OpenAiChatDecoder` (`ProtocolAdapters.cpp:748`) re-implements `emitted_any_`, `on_event_`, `pricing_`, `max_buffer_bytes_`, `buffered_tool_bytes_`, `response_model_`, JSON parsing, and finish logic independently — and has its own error mapping table (`MapStreamError`, lines 811–830) separate from `ClassifyStreamErrorFields` (lines 234–260).
4. **Provider/model prefix splitting (`P1`, F-10):**
   - 5 implementations: `ModelTypes.cpp:116` (`SplitProviderPrefix`), `ModelRuntime.cpp:361` (`ExtractKnownPrefix`), `ModelRuntime.cpp:1118` (`ResolveRouteExplicit`), `ModelRuntime.cpp:1278` (`ExtractProviderPrefix`), and `ProtocolAdapters.cpp:125` (`StripProviderPrefix`).
5. **Minor duplications:**
   - `kDefaultCacheTtl{3600}` defined in both `ModelRuntime.hpp:154` and `AiInternal.hpp:163`.
   - `kMaxOAuthRespBytes` / `kMaxOAuthHttpResponseBytes` (1 MiB) defined in both `ModelRuntime.cpp:1664` and `OAuthLogin.cpp:43`.
   - `RunStreamTask` (`ModelRuntime.cpp:1695-1778`) resolves the route twice (once in `PrepareStreamAuthTask`, once in `PrepareStreamAdapter`) and instantiates a new `StreamingProtocolAdapter` per request (**F-14**, `P2`).
   - `OAuthLogin.cpp` could also split its 1,465 LOC cleanly into loopback PKCE (`OAuthPkce.cpp`), device-code flows (`OAuthDeviceCode.cpp`), and session orchestration (`OAuthLogin.cpp`) once convenient, though it still has 535 lines of headroom.

---

## 5. Dead Code & Architectural Decay Risks

### 5.1 `PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST` (`ModelRuntime.hpp::RecordedRequests`) — `Trade-off` (T-01)

`scripts/check_architecture_rules.py:48-51` allowlists `('include/pike/ai/ModelRuntime.hpp', 'RecordedRequests')` (both overloads at `ModelRuntime.hpp:328` and `ModelRuntime.hpp:355`).

- **Why it is safe today:** `InferenceView` and `ConstInferenceView` are non-owning value handles wrapping `Impl*`. Calling `rt.Inference().RecordedRequests()` creates a temporary prvalue `InferenceView` and returns a `std::span<const InferenceRequest>` borrowing from `Impl::mock_adapter->requests_`, NOT from the temporary view. Annotating `RecordedRequests()` with `PIKE_LIFETIMEBOUND` would trigger `-Wdangling-gsl` false positives across dozens of tests (`tests/frontend/SessionChannelTest.cpp`, `tests/session/CodemodeCacheStabilityTest.cpp`, etc.).
- **Residual decay risk:** The span is invalidated on the next `Stream()` call (vector reallocation) or `ModelRuntime` move/destruction. Keeping it on `InferenceView` rather than returning a `const` snapshot or clearly noting `// non-owning view of Impl` works today, and `ModelRuntime.hpp` already guards `rt.Inference()` itself with `PIKE_LIFETIMEBOUND` (lines 511–518).

### 5.2 Stale Presets, Hardcoded Fallbacks & Contract Drift

- **`kCodexFallback` (`CatalogEngine.cpp:899-943`, `P0` F-03):** Directly violates the `Provider Preset` rule (*"zero compiled-in model IDs"*) and stamps hardcoded entries with `MetadataProvenance::kDeclared`. Worse, the IDs (`gpt-5.6-*`, `gpt-6*`) age out silently when OpenAI rotates models, and because `CatalogEngine.cpp:1103` skips `/models` refresh for `IsOpenAiCodexOAuthRoute`, they never self-update.
- **Asymmetric `github-copilot` route (`ModelRuntime.cpp:303-317`, `P2` F-16):** Synthesizes an unconfigured route with hardcoded URL while absent from `kProviderPresets`, causing `ProviderPresets()` and `ProviderStatuses()` to disagree when unlogged vs logged.
- **Dual cost origin representation (`StreamEvent.hpp:61-75`, `P2` F-21):** `TokenCost::total_from_provider` is retained as a persisted compatibility bit alongside `CostSource Source()`.
- **Dual protocol fields (`ProviderTypes.hpp:143-147`, `P2` F-21):** `ProviderRouteConfig` holds both `std::optional<ProviderProtocol> protocol` and `std::string protocol_name` to preserve invalid config strings.
- **Recent churn hotspot (`git log`):** The last 15 commits on `include/pike/ai` + `src/ai` show intense coupling around Codex OAuth, credential ordering (`ADR-0015`), Anthropic output limits, provider settings/trust reloads, and native tool updates — every new provider feature currently lands inside `ProtocolAdapters.cpp` or `ModelRuntime.cpp`. With **18 and 34 lines of budget headroom** remaining, the next non-trivial PR will be forced either to split these files under time pressure or to add awkward indirections.

### 5.3 Dead/Underused Symbols Check

- No orphan headers in `include/pike/ai/` or `src/ai/` (enforced by `check_no_orphan_public_headers` / `check_no_orphan_private_headers`).
- `SetProject` (`ModelRuntime.hpp:471`), `BuiltinOAuthProviders` / `FindBuiltinOAuthProvider` / `SupportsBuiltinOAuth`, `ProviderPresets`, `DefaultBaseUrlForProtocol`, `InferProviderPresetFromModelId`, `ParseCacheRetention`, `ParseModelKind`, `ParseInputModality`, and `ParseMetadataProvenance` all have live production callers across `src/ai/`, `src/session/`, `src/tools/`, `src/cli/`, and `src/tui/`.
- **Minor unused redundancy:** `ModelRuntime::Impl::KnownProviderNames` (`ModelRuntime.cpp:1049-1056`) duplicates `CatalogEngine::AllKnownProviderNames` (`CatalogEngine.cpp:773-781`) without sorting.

---

## 6. Current Reality vs Zero-Debt Target Architecture

| Dimension | Current Reality (`f00e9d0e`) | Zero-Debt Target Architecture |
|-----------|------------------------------|-------------------------------|
| **File modularity** | `ProtocolAdapters.cpp` (3,966/4,000), `ModelRuntime.cpp` (2,882/2,900) — near hard ratchet failure | 1 file per protocol adapter (~300–760 LOC), shared `StreamingTransport` + `WireCommon` + `UsageCostParser`, separate `MockAdapter.cpp`, `OAuthRefresh.cpp`, `RuntimeTasks.cpp`, `RuntimeConfigLoader.cpp` |
| **Env & config purity** | 10 `getenv` sites hide ~20+ dynamic/OAuth env reads; `ProbeCommand` bypasses `Open()` | Zero `getenv` in `src/ai/` except explicit opt-in mock factory helper (or pushed to CLI/config); single resolved `RuntimeConfig` builder shared by all 5 L1 entrypoints |
| **Credential & OAuth handling** | Split/diverging OAuth exchange vs refresh; raw 256 B body leak on refresh error; uncached `!command` string returned as `api_key`; `stored_oauth` copied into `stored_api_keys` | Single shared `OAuthTokenCodec` (overflow-safe `expires_in`, redacted `SafeOAuthErrorCode`, unified Anthropic JSON / form builder); explicit `CredentialSource` variant (no sentinel `!command` string); `stored_oauth` and `stored_api_keys` strictly disjoint |
| **Provider wire isolation** | `openai_lark_grammar`, `tool_additions`/`tool_changes`, magic signature prefixes, and `OpenAiChatDecoder` cross-vendor keys leak upward | Generic `freeform_grammar { syntax, definition }`, single unified tool-delta model with adapter-internal lowering, typed opaque replay blob `{ kind, id, payload }`, `OpenAiChatDecoder` inheriting `StreamDecoderBase` with gateway-specific usage extensions isolated |
| **Model catalog & provenance** | `kCodexFallback` hardcodes 11 model IDs marked `kDeclared`; Codex URL overridden only inside `BuildProtocolAdapter`; 5 scattered model-family heuristic tables | Zero compiled-in model IDs in `CatalogEngine` (or explicit `kHeuristic` fallback table clearly separated from `kDeclared`); Codex endpoint resolved once inside `EffectiveRoute()`; single centralized `ModelFamilyTable` |
| **Persistence boundary** | `ModelRuntime.cpp` owns transactional `config.json` + `0600` creds writes and manual rollback | `pike_config` owns atomic dual-file provider persistence; `ModelRuntime` consumes config snapshots and triggers reload |
| **Stream execution efficiency** | `RunStreamTask` resolves route twice and allocates a new adapter per request; inverted `idle_timeout` convention | Single route resolution + pooled/reusable per-protocol adapter handle; explicit `std::optional<std::chrono::milliseconds>` idle timeout semantics |

### Recommended Remediation Sequencing (Follow-up Tasks)

1. **Quick `P0` hardening (low risk, high value):** Unify `ParseOAuthRefreshResponse` with `ParseTokenEndpointJson` (redaction + overflow check), redact raw 512 B fallback body in `ClassifyProviderError`, and move Codex base-URL resolution into `EffectiveRoute()` while fixing `kCodexFallback` provenance.
2. **Unblock monolith ratchets (`P1`):** Split `ProtocolAdapters.cpp` into 7 focused files under `src/ai/` (retiring its `FILE_LINE_BUDGETS` entry) and extract `OAuthRefresh.cpp` + `RuntimeTasks.cpp` + `RuntimeConfigLoader.cpp` from `ModelRuntime.cpp` (retiring its entry too).
3. **Close env & L1 bootstrap leaks (`P0`/`P1`):** Thread OAuth overrides and `api_key_env` values through explicit config/options instead of `ReadEnvOrEmpty`/`ReadEnvNonEmpty` wrappers, and unify `ProbeCommand` with the same runtime bootstrap helper used by `SessionChannel`/`DaemonCommand`/`GenerateCommand`.
4. **Consolidate duplicated heuristics & decoders (`P1`/`P2`):** Migrate `OpenAiChatDecoder` onto `StreamDecoderBase`, unify `<provider>/<model>` prefix splitting, consolidate model-family heuristics, and share Anthropic OAuth beta header construction between `CatalogEngine` and `AnthropicAdapter`.
