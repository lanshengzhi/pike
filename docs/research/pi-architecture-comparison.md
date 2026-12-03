# Pike vs. Pi Architectural Clarity Comparative Research

> **Scope**: Primary-source-only engineering comparison of both repositories — **Pike** (`/home/lansy/Work/github/coding-agent/pike`: `CMakeLists.txt`, `cmake/ArchitectureBoundary.cmake`, `scripts/check_architecture_rules.py`, `GLOSSARY.md`, all 11 accepted ADRs under `docs/adr/`, all public headers under `include/pike/`, and core implementations under `src/`) and **Pi** (`/home/lansy/Work/github/coding-agent/pi`: `package.json`, `packages/*/package.json`, `scripts/check-entry-graphs.mjs`, and core sources across `packages/{schema,telemetry,ai,agent,durable,env,mcp,codemode,tui,coding-agent,chord}/src/`).
>
> **Core Question**: Referencing `pi`, from `pike`'s positioning (Linux-native C++23, single-threaded `epoll` + coroutines, standalone binary, no in-process extension VM, offline determinism), how can `pike`'s architectural clarity be elevated by an order of magnitude?
>
> **Status**: Primary-source research note (Focus Area 3 — Model & Provider control-plane unification — has been specified into GitHub Spec `#84` and sub-tickets `#85`–`#91`; remaining focus areas remain available for subsequent deepening passes).

---

## Executive Summary: 6 Primary-Source Findings

Start with a counter-intuitive premise that frames every comparison below: **`pi` currently hosts two architectural generations in one monorepo**. Its first-generation CLI product stack (`pi-ai` → `pi-agent-core` → `pi-coding-agent` + `packages/tui` + `pi-mcp` + `pi-codemode`) is highly disciplined in splitting foundational capability libraries and enforcing entry-graph dependency budgets, yet its product package `packages/coding-agent` itself grew monolithic controllers (`agent-session.ts` at 4,612 LOC, `interactive-mode.ts` at 7,452 LOC). Its second-generation runtime stack (`pi-durable` + `pi-env` + `pi-telemetry` + `chord`) was designed specifically to escape that monolith, decomposing "configuration / live run / input queue / provider routing / usage / task execution / read-only projection" into orthogonal small modules under `packages/durable/src/harness/`.

Measured strictly against `pike`'s positioning, six highest-leverage findings emerge:

1. **Pike's low-level determinism and mechanical guardrails already surpass the Gen-1 Pi product stack; the real bottleneck to an order-of-magnitude clarity jump is that 8 coarse layers flatten 15+ heterogeneous subsystems together.** Pike totals `include/pike/` 73 files (8,813 LOC) + `src/` 203 files (97,740 LOC) ≈ **106,553 LOC**, of which `pike_tools` (26,745 LOC / 59 files) and `pike_tui` (33,028 LOC / 58 files) alone account for **61.2%** of all implementation code, each compiled as a flat static library with no internal subdirectory boundary.
2. **`pike_tools` bundles 4 completely distinct capability domains, whereas Pi isolates 3 of them with zero cross-talk.** `src/tools/` flatly mixes the MCP protocol/transport/OAuth stack (17 files / 7,098 LOC), QuickJS `codemode` sandbox and worker (9 files / 5,726 LOC), built-in `bash`/`read`/file/search tool kernels (27 files / 10,433 LOC), and generic tool registration/scheduling pipeline (6 files / 3,488 LOC). By contrast, Pi isolates `packages/mcp` (5,802 LOC), `packages/codemode` (3,032 LOC, zero internal dependencies), and concrete built-in tools cleanly.
3. **`pike_tui` mixes a reusable terminal rendering engine (11,227 LOC) with Pike's interactive product application (21,801 LOC), evolving a 5,664-LOC `TuiController` monolith.** `TuiController` spans 5 `.cpp` files plus a 465-line header, holds 80+ member fields, implements 29 `OverlayHost` virtual callbacks, and bypasses `SessionChannel` to instantiate a second `HttpClient` (`src/tui/TuiProviders.cpp:49-54`) and `ProcDriver` (`src/tui/TuiController.hpp:452`); meanwhile `OverlayController.hpp` (865 LOC) packs all 13 overlay states into one central header. By contrast, Pi extracts terminal rendering, input, and primitives into zero-dependency `packages/tui` (20,427 LOC).
4. **`SessionCoordinator` and `ReadModelBase` absorb excessive non-conversation responsibilities.** `SessionCommand` (28 variants) funnels prompt execution, history DAG storage, model parameters, workspace resource/trust/`config.json` writes, MCP lifecycle, and user `!bash` into `SessionCoordinator::Impl` (4,375 LOC across 4 core files). `ReadModelBase` further pulls `ReadTheme`, `ReadKeybindings` (including raw JSON), the full `TuiSettings` struct, and one-shot UI prefill fields (`forked_editor_text`) down into `Headless Core` (`include/pike/session/ReadModel.hpp:71-126, 219-227`). Compare `packages/agent` (6 files / 2,549 LOC) and `packages/durable/src/harness/` orthogonal state decomposition in Pi.
5. **The Model / Provider control plane is fragmented across 4 layers with active behavioral divergence.** `ProviderAdapter` conflates wire streaming with catalog/selection virtual methods (`include/pike/ai/ProviderAdapter.hpp:87-161`); `SessionChannel.cpp:287-328` and `ProviderManager.cpp:98-132` duplicate `Settings -> pike_ai` bridging with divergent invalid-protocol fallbacks (`kAnthropicMessages` vs. `kOpenAiChatCompletions`); `SessionChannel.cpp` defines two copies of `ExtractKnownProviderPrefix` (`:509` and `:1003`) with hardcoded model-family prefix heuristics in `pike_frontend` (`:1048-1058`); and `src/ai/ProviderAdapters.cpp` packs all 4 wire protocols into one 1,617-LOC file. Compare the single authoritative `ModelRuntime` in Pi (`packages/coding-agent/src/core/model-runtime.ts`) and `packages/ai/src/api/*` (one file per protocol).
6. **Pike's architecture rules guard only the coarse 8-target DAG, lacking Pi-style entry dependency budgets and intra-layer subdomain checks.** `include/pike/session/ReadModel.hpp` (615 LOC) and `SessionChannel.hpp` (235 LOC) carry wide cross-layer header fanout; intra-layer dependencies are unchecked; 5 `std::shared_ptr<bool>` cancel/completion flags bypass `shared_bool_liveness_guard` because their names do not contain `alive`; and `SessionChannel.cpp` / `main.cpp` still pass runtime state through process-global `::setenv("ALL_PROXY")` / `::setenv("PIKE_AGENT_DIR")`.

---

## 1. Pike's Current Positioning, Invariants, and Module Reality

### 1.1 Positioning and Hard Invariants (ADRs 0001–0012)

Distilled from [README.md](../../README.md), [AGENTS.md](../../AGENTS.md), [GLOSSARY.md](../../GLOSSARY.md), and the 11 accepted ADRs:

| Dimension | Locked Decision | Authoritative Source |
| :--- | :--- | :--- |
| **Execution Model** | Linux-only, C++23, `-fno-exceptions -fno-rtti`; all I/O and state machines run on the single-threaded `epoll` `EventLoop` + `Task<T>` coroutines; threads confined to `src/support/OffloadPool.cpp`; subprocesses confined to `ProcDriver` | [ADR-0001](../adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md), `scripts/check_architecture_rules.py:68-118, 762-802` |
| **Message & Frontend Seams** | Three-stage message model (`ConversationRecord` → stateless cache-monotonic `ContextCompiler` → product-neutral `InferenceRequest`); frontends act strictly through `SessionChannel`, `SessionCommand`, and single `ReadModel` (`Apply(Base, Patches...) == Snapshot()`); zero terminal escapes in `Headless Core` | [ADR-0002](../adr/0002-three-stage-message-model-and-single-read-model.md), `scripts/check_architecture_rules.py:914-922` |
| **Interrupt Semantics** | `Aborted` is a first-class terminal outcome of a `Prompt Run` (not an error); cancellation takes precedence over in-flight errors | [ADR-0003](../adr/0003-aborted-first-class-terminal-outcome.md) |
| **TUI Rendering** | Exception-free line-buffered differential terminal renderer (`fullscreen` + `regular` modes); `md4c` and Unicode tables confined to `pike_tui` | [ADR-0004](../adr/0004-line-buffered-differential-terminal-renderer.md) |
| **Engineering & Contracts** | Six-dimension `Agentic Ergonomics` bar; single `snake_case` `Wire Struct` deriving parsing, serialization, and schema; zero legacy aliases | [ADR-0005](../adr/0005-agentic-ergonomics.md) |
| **Standalone Hosting & Extensibility** | Single native binary, zero mandatory daemons; direct in-process provider streaming; append-only JSONL session store; **explicitly rejects an in-process extension scripting VM** (extensibility via MCP / Skills / Prompt Templates / Themes / JSON-RPC); model-facing tool orchestration confined to process-isolated QuickJS-ng | [ADR-0007](../adr/0007-native-runtime-boundaries-and-multi-session-hosting.md), [ADR-0012](../adr/0012-process-isolated-quickjs-codemode-sandbox.md) |
| **Model Catalog & Credentials** | Zero compiled-in model ID table; four-tier `Model Catalog` with explicit `Metadata Provenance` and first-class `unknown`; private `0600` `Provider Credential Store` | [ADR-0008](../adr/0008-discovered-model-catalog-and-provider-credentials.md) |
| **Core Tool Kernels** | Five-stage pure-value `read` projection kernel (zero image codec libraries); five-stage stateless auto-backgrounding `bash` kernel + disk-backed rolling `Output Spill` + distinct `Settled`/`Quiescent` states | [ADR-0009](../adr/0009-literal-multi-budget-read-projection-kernel-and-zero-codec-image-gate.md), [ADR-0010](../adr/0010-stateless-auto-backgrounding-bash-kernel-and-rolling-spill.md) |
| **Public-Seam Testing** | Zero private `src/` includes in `tests/` (enforced by CMake and static script); real OS resources with lightweight doubles confined to external seams (`MockAdapter`, fake MCP processes, `OffloadPool::CreateInline`, `TerminalPort`) | [ADR-0011](../adr/0011-public-seam-testing-and-zero-private-test-includes.md), `scripts/check_architecture_rules.py:1056-1089` |

### 1.2 Target Dependency DAG and Module Metrics

Per `CMakeLists.txt:41-112`, `cmake/ArchitectureBoundary.cmake:63-91`, and `scripts/check_architecture_rules.py:122-133`, Pike's 8 static libraries, 1 internal interface library (`pike_json`), and 1 executable (`pike`) form a strict acyclic graph:

```text
  Headless Core:
    pike_support (libcurl PRIVATE)
      ├── pike_config  (pike_json PRIVATE)
      └── pike_ai      (pike_json PRIVATE)
            └── pike_tools   (links pike_ai, pike_support PUBLIC; pike_config, pike_json, qjs PRIVATE)
                  └── pike_session (links pike_ai, pike_config, pike_tools, pike_support PUBLIC; pike_json PRIVATE)

  Frontends & Entry:
    pike_session ──▶ pike_frontend
                       ├── pike_cli (pike_json PRIVATE)
                       └── pike_tui (pike_json, md4c PRIVATE)
                             └── pike (src/app/main.cpp)
```

Measured file counts, LOC, and public cross-layer header fanout:

| CMake Target | Public Headers (`include/pike/<layer>`) | Implementation (`src/<layer>`) | Share of `src/` LOC | External `pike/*` Headers Included by Public Headers | Primary Responsibilities & Current Characteristics |
| :--- | :---: | :---: | :---: | :---: | :--- |
| `pike_json` | 0 | 1 file / 40 LOC | 0.04% | 0 | Internal Glaze wrapper enforcing RFC-8259 control-character escaping |
| `pike_support` | 20 files / 2,628 LOC | 16 files / 4,984 LOC | 5.1% | 0 | `EventLoop`, `Task<T>`, `ProcDriver`, `HttpClient`, `OffloadPool`, `Result`, `UniqueFd`; **exceptionally clean base** |
| `pike_config` | 10 files / 962 LOC | 10 files / 4,157 LOC | 4.3% | 1 (`support/Result.hpp`) | Paths, Trust, Credential Store, Skills/Prompts/ContextFiles, `Settings` (currently embeds full `TuiSettings`) |
| `pike_ai` | 16 files / 1,746 LOC | 12 files / 6,751 LOC | 6.9% | 6 (`support/*`) | 4 protocol adapters (all in 1,617-LOC `ProviderAdapters.cpp`), `ModelCatalog`, `ModelRouter`, `ModelResolver`, `MockAdapter` |
| `pike_tools` | 7 files / 845 LOC | **59 files / 26,745 LOC** | **27.4%** | 8 (`ai/*`, `support/*`) | **4 subsystems mixed**: MCP (7,098), Codemode (5,726), Bash (3,788), Read (3,274), other builtins (3,371), Pipeline/Schemas (3,488) |
| `pike_session` | 9 files / 1,736 LOC | 31 files / 12,476 LOC | 12.8% | **15** (`ai/*`, `config/*`, `support/*`, `tools/*`) | Store/codec (4,190), Coordinator/lifecycle/resources/MCP attach (3,778), Context/Compaction (1,931), PromptRun (1,808), ReadModel (769) |
| `pike_frontend` | 2 files / 465 LOC | 5 files / 3,142 LOC | 3.2% | **13** (`ai/*`, `config/*`, `session/*`, `support/*`) | `SessionChannel` (1,732) + `ProviderManager` (980) + `ModelControls` (318) + `ProviderConfigBridge` (112) |
| `pike_cli` | 7 files / 289 LOC | 10 files / 6,250 LOC | 6.4% | 3 (`ai/ModelMessage`, `frontend/SessionChannel`, `support/Result`) | `CliApp` (1,056), `RpcMode` (1,255), `ProviderCommand` (1,177), `McpCommand` (908), `JsonEventStream` (800), `PrintMode` (425) |
| `pike_tui` | 2 files / 142 LOC | **58 files / 33,028 LOC** | **33.8%** | 2 (`frontend/SessionChannel`, `support/Result`) | **Engine + product mixed**: Terminal/render/input/layout/Markdown/Theme (11,227), `TuiController` family (7,319), 13 Overlays (7,841), Transcript/Editor/ToolCards (6,641) |
| `app` (`pike`) | 0 | 1 file / 167 LOC | 0.2% | — | Thin entry point `src/app/main.cpp` |
| **Total** | **73 files / 8,813 LOC** | **203 files / 97,740 LOC** | **100%** | — | Lean public headers overall, but implementation mass concentrates heavily in `pike_tools` and `pike_tui` |

**Pike strengths to preserve (do not regress during refactors)**:
- **Zero third-party header leakage & public-seam testing**: `ALLOWED_PUBLIC_THIRD_PARTY_HEADERS = frozenset()` (`scripts/check_architecture_rules.py:30`) and zero private `src/` test includes (ADR-0011) let `pike_tui` hide 33,028 LOC behind just 2 public headers (142 LOC), enabling deep internal refactors without breaking test compilation boundaries.
- **Mechanical SSOT guardrails**: `ArchitectureBoundary.cmake` and `check_architecture_rules.py` jointly enforce the DAG, single-threaded discipline, exception-free stdlib usage, `RunUntil` boundaries, and RAII handles.
- **Deterministic runtime kernels**: `pike_support`, the five-stage `read` kernel, the five-stage `bash` kernel + rolling `Output Spill`, cache-monotonic `ContextCompiler`, and deterministic `ReadModel` patching (`Apply(Base, Patches...) == Snapshot()`) are already cohesive deep modules.

---

## 2. Architecture Layering and Sources of Clarity in Pi

### 2.1 Monorepo Package Graph and Two-Generation Coexistence

Verified from `/home/lansy/Work/github/coding-agent/pi/package.json:15-16` and each `packages/*/package.json`:

```text
  Zero-Dependency / Thin Primitive Packages:
    @earendil-works/pi-telemetry (8 files,  1,630 LOC)   [deps: none]
    @earendil-works/pi-schema    (43 files, 4,852 LOC)   [deps: none]
    @earendil-works/pi-codemode  (16 files, 3,032 LOC)   [deps: none]
    packages/tui (terminal UI)   (47 files, 20,427 LOC)  [deps: none]

  Protocol & Capability Packages:
    @earendil-works/pi-mcp       (33 files, 5,802 LOC)   [deps: pi-schema]
    @earendil-works/pi-ai        (221 files, 30,127 LOC) [deps: pi-schema, pi-telemetry]

  ┌────────────────────────────────────────────────┬────────────────────────────────────────────────┐
  │ Gen-1 Interactive CLI Product Stack            │ Gen-2 Durable / Multi-Host Runtime Stack       │
  ├────────────────────────────────────────────────┼────────────────────────────────────────────────┤
  │ @earendil-works/pi-agent-core                  │ @earendil-works/chord                          │
  │   (6 files, 2,549 LOC)                         │   (367 files, 85,325 LOC) [schema, telemetry]  │
  │   [deps: pi-ai, pi-schema]                     │          │                                     │
  │          │                                     │          ▼                                     │
  │          ▼                                     │ @earendil-works/pi-durable                     │
  │ @earendil-works/pi-coding-agent                │   (111 files, 36,519 LOC)                      │
  │   (266 files, 79,837 LOC)                      │   [chord, pi-ai, codemode, images, schema, tel]│
  │   [agent-core, ai, codemode, mcp, schema, tui] │          │                                     │
  │                                                │          ▼                                     │
  │                                                │ @earendil-works/pi-env                         │
  │                                                │   (9 files, 2,697 LOC) [chord, durable]        │
  └────────────────────────────────────────────────┴────────────────────────────────────────────────┘
```

### 2.2 Six Structural Sources of Clarity in Pi (Source-Verified)

1. **Fine-grained package cuts by pure capability domain rather than coarse horizontal buckets**:
   - `packages/mcp` (`packages/mcp/src/index.ts:1-109`) owns only MCP protocol, transports (`stdio`/`pipe`/`streamable-http`), OAuth, and config validation; it has zero knowledge of agent loops, sessions, or built-in filesystem tools.
   - `packages/codemode` (`packages/codemode/src/index.ts:1-66`) has **zero internal dependencies**, providing declaration generation (`declarations.ts`), source parsing (`source.ts`), and sandbox host seams (`runtime/execution.ts`, `host.ts`, `inline.ts`, `remote.ts`) decoupled from concrete tool registries.
   - `packages/tui` (`packages/tui/src/index.ts:1-206`) has **zero internal dependencies**, composing a generic terminal UI engine over a narrow `Terminal` port (`packages/tui/src/terminal.ts:86-140`) with zero LLM, session, MCP, or provider concepts.
   - `packages/agent` (6 files / 2,549 LOC, `packages/agent/src/agent-loop.ts` & `types.ts`) owns strictly the turn/tool loop and queue injection hooks (`getSteeringMessages`/`getFollowUpMessages`), avoiding `pi-ai/compat` by default (`packages/coding-agent/src/core/sdk.ts:43-46`).
2. **Decoupling wire protocol implementations from the `Models` runtime abstraction inside `pi-ai`**:
   - `packages/ai/src/index.ts:1-50` keeps the root entry side-effect free (no generated catalog, provider factories, or OAuth); wire protocols live one-per-file under `packages/ai/src/api/` (53 files: `anthropic-messages.ts`, `openai-responses.ts`, `google-generative-ai.ts`, etc.); auth strategies live under `packages/ai/src/auth/` (19 files); and runtime model discovery/dispatch sits behind `Models` (`packages/ai/src/models.ts:147-175`).
   - `packages/coding-agent/src/core/model-runtime.ts:174-250` supplies a **single** `ModelRuntime implements Models` converging `auth.json`, `models.json`, cache files, availability snapshots, and serialized credential writes.
3. **Explicit split between cwd-bound services (`AgentSessionServices`) and session replacement lifecycle (`AgentSessionRuntime`)**:
   - `packages/coding-agent/src/core/agent-session-services.ts:73-80, 135-211`: `createAgentSessionServices()` constructs `{ modelRuntime, settingsManager, resourceLoader, diagnostics }` purely without creating a session, printing, or exiting.
   - `packages/coding-agent/src/core/agent-session-runtime.ts:74-453`: `AgentSessionRuntime` owns `/new`, `/resume`, `/fork`, `importFromJsonl` teardown → recreate → rebind lifecycles and cross-replacement diagnostic deduplication (`takeUnreportedDiagnostics()`).
4. **Gen-2 `pi-durable/harness` orthogonal state documents + isolated tasks + pure read projection**:
   - `packages/durable/src/harness/` decomposes the 4,612-LOC Gen-1 `agent-session.ts` into:
     - 5 orthogonal state documents: `AgentDoc` (`harness/agent.ts:47-55`), `LiveDoc` (`harness/live.ts:167-231`), `InboxDoc` (`harness/inbox.ts`), `ProviderDoc` (`harness/provider.ts`), and `UsageDoc` (`harness/usage.ts`);
     - 3 isolated task runners: `GenerationTask` (`harness/generation.ts`), `ToolTask` (`harness/tool.ts`), `CompactionTask` (`harness/compaction.ts`);
     - Pure incremental context projection (`harness/context.ts:52-130, 184-236`);
     - Read-only synthesized view (`ConversationViews`, `harness/view.ts:37-48, 78-84`) with zero TUI theme or keybinding leakage.
5. **Mechanical entry-point dependency budgets**:
   - `scripts/check-entry-graphs.mjs:1-126` enforces **"Entry points are cost contracts"** — capping reachable source file counts (`maxFiles`) and forbidding specific path prefixes (`forbid`) per public export (e.g., `packages/ai` `./models` capped at 20 files and forbidden from reaching `providers/`; `packages/mcp` root capped at 18 files and forbidden from `packages/schema/src/`; `packages/durable` `./tools` capped at 27 files and forbidden from `images/`).
6. **Crisp coding discipline (Chord v2 / Durable standards)**:
   - `pi/AGENTS.md:36-46`: one concept per file (split by concept, never by arbitrary line count), no kitchen-sink helper files, no boolean mode-switching parameters (split functions or use tagged unions), tagged unions for all states/outcomes, explicit trust-boundary comments on runtime checks.

> **Calibration Note (Do Not Idealize Pi)**: The Gen-1 product layer in Pi exhibits severe monoliths of its own — `packages/coding-agent/src/core/agent-session.ts` (4,612 LOC) and `packages/coding-agent/src/modes/interactive/interactive-mode.ts` (7,452 LOC). What transfers cleanly to Pike is **not** that Gen-1 product monolith, but its **orthogonal foundational capability libraries, mechanical entry-graph budgets, `Services`/`Runtime` separation, and Gen-2 `pi-durable/harness` state-domain decomposition**.

---

## 3. Architectural Gap Diagnosis Through Pike's Positioning

All seven diagnoses below cite primary source evidence from both repositories, identify the underlying structural friction, and record any ADR interaction.

### Gap 1: `pike_tools` Is a Flat 26,745-LOC Catch-All Mixing 4 Independent Subsystems (59 Files)

- **Pike Source Evidence**:
  - `CMakeLists.txt:68-74` globs all 59 `src/tools/*.cpp` files into one static library `pike_tools`, forcing it to link `pike_ai`, `pike_support`, `pike_config`, `pike_json`, and `qjs`.
  - `src/tools/` actually houses 4 library-sized subsystems:
    1. **MCP client / protocol / OAuth stack** (17 files / 7,098 LOC: `McpConfig.cpp` 1,169, `McpProtocol.cpp` 828, `McpOAuth.cpp` 827, `McpToolSource.cpp` 664, `McpHost.cpp` 591, `McpHttpClient.cpp` 545, `McpStdioClient.cpp` 524, `McpOAuthLoopback.cpp` 450, `McpPeer.cpp` 337, etc.);
    2. **QuickJS Codemode sandbox & worker** (9 files / 5,726 LOC: `CodemodeWorker.cpp` 1,972, `CodemodeExecutor.cpp` 1,039, `CodemodeDeclarations.cpp` 1,034, `ToolPipelineCodemode.cpp` 775, etc.);
    3. **Built-in tool kernels** (27 files / 10,433 LOC: Bash kernel 3,788 + Read kernel 3,274 + File/Search/Edit/Diff 3,371);
    4. **Tool registration / validation / scheduling / ranking pipeline** (6 files / 3,488 LOC: `ToolPipeline.cpp` 1,469, `ToolWireSchemas.cpp` 1,001, `ToolSearchRanker.cpp` 518, etc.).
  - `include/pike/tools/` (7 headers) mixes generic pipeline contracts (`ToolPipeline.hpp`), MCP host/config (`McpHost.hpp`, `McpConfig.hpp`), and concrete tool wire/worker entries (`BashDetailsWire.hpp`, `CodemodeDetailsWire.hpp`, `CodemodeWorker.hpp`, `BackgroundJob.hpp`).
  - MCP spans 3 layers (`pike_tools`, `pike_session`'s `SessionMcpAttachment.cpp` 677 LOC, and `pike_cli`'s `McpCommand.cpp` 908 LOC), and `McpHost.hpp:25, 88-97` takes concrete `ToolPipeline&` directly.
- **Pi Source Comparison**:
  - `packages/mcp` (5,802 LOC, depending only on `pi-schema`) is completely independent of tool pipelines and sessions (`packages/mcp/src/index.ts:1-109`);
  - `packages/codemode` (3,032 LOC, zero internal dependencies) bridges to host tools solely through a narrow invocation seam (`packages/codemode/src/index.ts:1-66`);
  - Built-in tools live cleanly inside `packages/coding-agent/src/core/tools/` and `packages/durable/src/tools/`.
- **Structural Friction**: Editing MCP OAuth or the QuickJS worker shares the same target and header namespace as built-in file tools; `ToolPipeline::Impl` (`src/tools/ToolPipelineImpl.hpp:200-325`) directly embeds `BashExecutor` and `CodemodeExecutor`, dragging `qjs` and `pike_config` into the entire tool layer's link closure.
- **ADR Impact**: Zero behavioral ADR conflict; extracting independent targets (`pike_mcp`, `pike_codemode`) only requires updating target lists in `CMakeLists.txt`, `cmake/ArchitectureBoundary.cmake`, `scripts/check_architecture_rules.py`, ADR-0011, and ADR-0012 (preserving self-exec worker and zero private test includes).

---

### Gap 2: `pike_tui` Mixes a Generic Terminal Engine with an Interactive Product App and a 5,664-LOC `TuiController` Monolith

- **Pike Source Evidence**:
  - `CMakeLists.txt:101-107` compiles all 58 `src/tui/` files (33,028 LOC) into one flat library containing:
    - **Domain-agnostic terminal/rendering engine** (27 files / 11,227 LOC: `DifferentialRenderer`, `FullscreenViewport`, `TerminalInput`, `TerminalCapabilities`, `TerminalSanitize`, `TerminalSession`, `Unicode`/`UnicodeTables`, `TextLayout`, `MarkdownRenderer`, `InlineImage`, `Theme`, `Keybindings`, `KeepAwake`);
    - **Pike interactive product app** (31 files / 21,801 LOC: `TuiController*`, `OverlayController` + 5 `*Overlay.cpp`, `TranscriptView`, `ToolRenderers`, `PromptEditor`, `Completion`, `StartupHeader`, `GitStatus`, `TuiApp`).
  - `TuiController` is the largest class in the repository: `src/tui/TuiController.hpp` (465 LOC) declares 120+ methods and 80+ fields across 5 `.cpp` files totaling **5,664 LOC** (`TuiController.cpp` 1,960 + `TuiCommands.cpp` 1,893 + `TuiRender.cpp` 897 + `TuiNavigation.cpp` 478 + `TuiProviders.cpp` 436).
  - Cross-concern leakage inside `pike_tui`:
    1. `TuiController` implements **29** `OverlayHost::On*` virtual callbacks (`src/tui/OverlayController.hpp:407-452`, `src/tui/TuiController.hpp:150-187`);
    2. `OverlayController.hpp` (865 LOC) centralizes state structs for all 13 overlays (`kModel` through `kComplete`) in one header;
    3. `TuiController` lazily creates a second `pike::HttpClient` (`src/tui/TuiProviders.cpp:49-54`) and a private `pike::ProcDriver session_trash_procs_` (`src/tui/TuiController.hpp:452`) for `/provider` probes and `/resume` trash deletion.
- **Pi Source Comparison**:
  - `packages/tui` (20,427 LOC, **zero internal dependencies**) isolates terminal rendering and widgets cleanly behind `Terminal` (`packages/tui/src/terminal.ts:86-140`).
  - Equally instructive is the cautionary example in Pi: `packages/coding-agent/src/modes/interactive/interactive-mode.ts` still reached 7,452 LOC, proving that extracting the terminal engine alone is insufficient unless slash commands, modal workflows, and dock/transcript state are also decomposed out of a single controller.
- **Structural Friction**: Without a compiler-enforced seam between rendering primitives and product workflows, `TerminalCapabilities.hpp:3` leaks `pike/config/Settings.hpp` and `Theme.hpp:3` leaks `pike/session/ReadModel.hpp`, while `TuiController` acts simultaneously as input router, view composer, command dispatcher, 13-overlay callback host, and HTTP/subprocess driver.
- **ADR Impact**: Fully aligned with ADR-0004 and ADR-0011; keeping `include/pike/tui/TuiSession.hpp` (`TerminalPort` + `TuiSession`) intact allows extracting `pike_term` beneath `pike_tui` with a 1-line ADR-0004 refinement confining `md4c` to `pike_term`.

---

### Gap 3: `SessionCoordinator` and `ReadModelBase` Conflate Conversation Core with Workspace Host and TUI Preferences

- **Pike Source Evidence**:
  - `include/pike/session/SessionCommand.hpp:196-205` bundles **28 commands** spanning 6 orthogonal domains into one `std::variant`: (1) Prompt execution & queue, (2) History DAG & session lifecycle, (3) Inference parameters, (4) Workspace trust / resource reload / `config.json` writes, (5) MCP runtime control, (6) Interactive user `!bash` & background jobs.
  - `src/session/SessionCoordinatorImpl.hpp:52-223` (core implementation across `SessionCoordinator.cpp` 1,465 + `PromptRun.cpp` 1,659 + `SessionResourceSync.cpp` 721 + `SessionLifecycleOps.cpp` 530 = **4,375 LOC**) owns `JsonlSessionStore`, `ConversationHistory`, `ReadModelBroker`, `PromptRun`, `active_compact`, `active_branch_summary`, a dedicated `ProcDriver user_bash_procs`, `ResourceLoader`, `session_trust_override`, `active_reload_*`, `active_mcp_*`, and `active_bg_stop_ops`.
  - **UI concepts leak downward into `Headless Core`**:
    - `include/pike/session/ReadModel.hpp:71-126` embeds `ReadTheme`, `ReadKeybindings` (including `raw_json`), and the entire `pike::config::Settings` (carrying 25+ `TuiSettings` fields) inside `ReadResources`.
    - `ReadModelBase` (`:175-228`) flattens 40+ fields mixing persisted history, transient streaming state, workspace resources, MCP status, and one-shot UI prefill fields (`forked_editor_text`, `last_export_path`).
  - `SessionCoordinatorImpl.hpp:212, 215` (`active_reload_cancelled`, `active_mcp_cancelled`) and `SessionMcpAttachment.cpp:129` (`finished`) use `std::shared_ptr<bool>` flags that evade `shared_bool_liveness_guard` (`scripts/check_architecture_rules.py:889-895`, which only matches variable names containing `alive`).
- **Pi Source Comparison**:
  - Gen-1 separates `packages/agent` (6 files / 2,549 LOC), `agent-session-services.ts` (239 LOC), and `agent-session-runtime.ts` (488 LOC).
  - Gen-2 `packages/durable/src/harness/` splits session state into 5 orthogonal documents (`AgentDoc`, `LiveDoc`, `InboxDoc`, `ProviderDoc`, `UsageDoc`) synthesized through `ConversationViews` (`harness/view.ts:37-48`) with zero TUI themes or keybindings in core state.
- **Structural Friction**: Over-applying "everything goes through `SessionCommand` + `ReadModel`" pulled workspace UI preferences, `config.json` writes, and user shell management into `SessionCoordinator`, inverting ADR-0002's UI-free `Headless Core` boundary.
- **ADR Impact**: Preserves ADR-0002's single `ReadModel` projection while requiring an explicit ADR-0002 clarification if TUI-only preferences (`TuiSettings`, themes, keybindings) move out of `pike_session` into `pike_tui`.

---

### Gap 4: Model & Provider Control Plane Fragmented Across 4 Layers with Active Behavioral Divergence

- **Pike Source Evidence**:
  1. **`ProviderAdapter` mixes transport and catalog seams**: `include/pike/ai/ProviderAdapter.hpp:87-161` couples streaming (`StartStream`/`Stream`/`Cancel`) with 5 catalog/selection virtual methods (`ValidateModel`/`SelectModel`/`ResolveModel`/`CatalogModels`/`StartRefreshCatalog`). All four wire adapters inherit useless default stubs, while `SessionChannel.cpp:121-285` has to maintain a 165-LOC `ConfiguredRouterAdapter` forwarding all 8 virtual methods solely to attach an `EventLoop` `http_idle_timeout_ms` watchdog.
  2. **Duplicated config bridge with active protocol-fallback divergence**:
     - `src/frontend/SessionChannel.cpp:287-328` (`BuildRouterConfig`) falls back to `kAnthropicMessages` on invalid `protocol` (`:297`);
     - `src/frontend/ProviderManager.cpp:98-132` (`BuildCatalogConfig`) falls back to `kOpenAiChatCompletions` on invalid `protocol` (`:108`).
  3. **Duplicated prefix/family heuristics outside `pike_ai`**: `SessionChannel.cpp` defines two `ExtractKnownProviderPrefix` functions (`:509-525` and `:1003-1060`), hardcoding `claude-`→`anthropic`, `gpt-`/`o1`/`o3`/`o4`/`codex-`→`openai`, and `gemini-`→`gemini` in `pike_frontend` (`:1048-1058`).
  4. **Duplicate HTTP & manager plumbing in TUI**: `src/tui/TuiProviders.cpp:49-65, 198-242` creates a second `pike::HttpClient` and temporary `ProviderManager` instances for `/provider` probes, then triggers `channel_.ReloadProviders(...)` afterward.
  5. **Monolithic protocol translation unit**: `src/ai/ProviderAdapters.cpp` packs all 4 wire protocols (`AnthropicAdapter:1238`, `OpenAiResponsesAdapter:1326`, `GeminiAdapter:1475`, `OpenAiCompatAdapter:1564`) into one 1,617-LOC `.cpp` file.
- **Pi Source Comparison**:
  - `packages/ai/src/api/` splits wire protocols one-per-file; `packages/ai/src/models.ts` isolates the `Models` runtime abstraction from wire protocols;
  - `packages/coding-agent/src/core/model-runtime.ts:174-250` provides one authoritative `ModelRuntime` consumed uniformly by CLI, sessions, and TUI.
- **Structural Friction**: Lacking a single concrete deep module owning provider config, credentials, probes, catalog cache, idle timeouts, and protocol dispatch forces every consumer (`pike provider`, `--list-models`, TUI `/provider`, headless exec cold probe) to duplicate bridging and probing logic.
- **ADR Impact**: Directly fulfills ADR-0008 and ADR-0005; unifying into a single concrete `pike::ai::ModelRuntime` (with private internal wire adapters and `SseParser` in `pike_support`) requires targeted updates to ADR-0007, ADR-0008, and ADR-0011 (tracked in Spec `#84`).

---

### Gap 5: `SessionChannel` (`pike_frontend`) Conflates Composition Root, Process-Global `::setenv` Side Effects, and Startup Pumps

- **Pike Source Evidence**:
  - `src/frontend/SessionChannel.cpp` (1,732 LOC) mixes 5 concerns: (a) mutating process-global environment via `::setenv("ALL_PROXY", ...)` / `::unsetenv("ALL_PROXY")` (`:645-649, :482-485`); (b) `ConfiguredRouterAdapter` (`:121-285`); (c) synchronous `EventLoop::RunUntil` startup pumps (`:458`, `:1208`); (d) model selection/cycling/reload and a second observer channel `SubscribeCatalogUpdated` (`:1522-1535`); (e) RAII composition root.
  - `src/app/main.cpp:91-92, 109-118` and `src/cli/HeadlessRuntime.hpp:190-191` similarly rely on `::setenv` (`PIKE_AGENT_DIR`, `PIKE_CONFIG_DIR`, `PIKE_DATA_DIR`, `PIKE_STATE_DIR`, `PIKE_OFFLINE`, `AI_AGENT`, `PIKE_CODING_AGENT`) as an implicit cross-layer parameter bus.
- **Pi Source Comparison**:
  - `packages/coding-agent/src/core/agent-session-services.ts:37-46, 135-147` accepts explicit `{ cwd, agentDir, settingsManager, modelRuntime }` values without mutating `process.env`;
  - `packages/coding-agent/src/core/agent-session-runtime.ts:29-41` separates service assembly from session replacement and returns structured startup diagnostics.
- **Structural Friction**: Global `::setenv` mutations prevent safely constructing multiple isolated `SessionChannel` instances concurrently in one process and force 7–13 `ScopedEnv` guards per test case across `SessionChannelTest`, `ProviderManagerTest`, and `TuiSessionTest`.
- **ADR Impact**: Fully compatible with ADR-0007 Decision 3 (`SessionChannel` remains the single RAII frontend seam) and strengthens ADR-0001.

---

### Gap 6: `pike_config::Settings` Embeds TUI Details and `pike_cli` Wire Contracts Drift

- **Pike Source Evidence**:
  - `include/pike/config/Settings.hpp:111-165, 177` defines 25+ pure UI fields (`TuiSettings`, `TerminalSettings`, `ImageSettings`, `MarkdownSettings`, `fullscreen_scrollbar`, `editor_padding_x`, `show_hardware_cursor`) inside `Headless Core`'s `pike_config`, propagating them through `ReadResources` and `ReadModelBase`; `UserSettingsPatch` (`:219-261`) flattens 38 unrelated runtime, provider, and UI fields into one patch struct.
  - `src/cli/RpcMode.cpp:53-74` mixes `camelCase` (`streamingBehavior`, `parentSession`, `modelId`, `customInstructions`, `excludeFromContext`, `outputPath`, `sessionPath`, `entryId`) and `snake_case` (`job_id`) in one 74-line all-optional `RequestWire`; `src/cli/JsonEventStream.cpp:102-145` maintains a private `ProtocolToWireApi` switch and hardcoded `provider == "google"` branch outside `pike_ai`.
- **Pi Source Comparison**:
  - `packages/durable/src/harness/agent.ts:69-90` keeps `HarnessSettings` strictly headless with zero UI fields;
  - `packages/coding-agent/src/modes/rpc/rpc-types.ts` (303 LOC) models RPC frames as a dedicated discriminated union contract rather than a single all-optional flat struct.
- **Structural Friction**: Changing a scrollbar or cursor preference ripples through `pike_config` → `pike_session` → `pike_tui`, while a flat all-optional `RequestWire` weakens compile-time contract checking.
- **ADR Impact**: Zero ADR conflict; wire-field renames in `RpcMode` would require an explicit compatibility decision, whereas splitting per-command `Wire Struct`s and moving protocol wire names into `pike_ai` are immediately safe.

---

### Gap 7: Wide Public Header Fanout, Zero Intra-Layer Guardrails, and Rule Blind Spots

- **Pike Source Evidence**:
  - **Wide header fanout**: `include/pike/session/` (9 headers) pulls 15 cross-layer public headers (`ReadModel.hpp` 615 LOC includes `ai` + `config` + `support` + `tools`); `include/pike/frontend/` (2 headers) pulls 13 cross-layer headers; `include/pike/ai/ProviderAdapter.hpp` inlines 130+ LOC of `StreamAwaiter` template implementation in a public header.
  - **Zero intra-layer checks**: `scripts/check_architecture_rules.py:122-133` guards only the 8 coarse targets, leaving the 59-file `src/tools/` and 58-file `src/tui/` directories completely unguarded internally.
  - **Rule blind spots & duplicated coroutine awaiters**: `shared_bool_liveness_guard` (`scripts/check_architecture_rules.py:889-895`) only flags `shared_ptr<bool>` variables whose names contain `alive`, letting 5 async state flags escape (`SessionCoordinatorImpl.hpp:212,215`, `SessionMcpAttachment.cpp:129`, `SessionChannel.cpp:346`, `ProviderAdapters.cpp:1585`); meanwhile `StreamAwaiter` (`ProviderAdapter.hpp:27-80`) and `AsyncOpAwaiter` (`src/tools/ToolPipelineImpl.hpp:56-196`) duplicate ~270 LOC of isomorphic `AsyncOp` → `Task<T>` coroutine bridging.
- **Pi Source Comparison**:
  - `scripts/check-entry-graphs.mjs` locks module boundaries permanently in CI via per-entry `maxFiles` and `forbid` budgets.
- **ADR Impact**: Directly reinforces ADR-0005 (`Agentic Ergonomics`) and ADR-0011 with zero conflict.

---

## 4. What NOT to Copy from Pi (Positioning Boundaries & Non-Goals)

Raising architectural clarity requires defending Pike's positioning. The following 6 Pi designs exist to serve a TypeScript extensible platform and multi-device sync stack and **must not** be copied into Pike:

| Pi Design | Source Location | Why It Does Not Fit Pike |
| :--- | :--- | :--- |
| **In-process JS/TS extension host & npm/git package manager** | `packages/coding-agent/src/core/extensions/` (5,181 LOC), `package-manager.ts` (3,029 LOC) | Contradicts Pike's README Non-Goals and [ADR-0007](../adr/0007-native-runtime-boundaries-and-multi-session-hosting.md). Pike's extension surfaces are MCP, Skills, Prompt Templates, Themes, and JSON/RPC; QuickJS is strictly confined to stateless process-isolated model tool orchestration ([ADR-0012](../adr/0012-process-isolated-quickjs-codemode-sandbox.md)). |
| **`chord` distributed object-sync runtime + `pi-durable` SQLite/multi-process task engine + `pi-env` remote SSH host** | `packages/chord/` (85,325 LOC), `packages/durable/src/{session,storage}/` (11,020 LOC), `packages/env/` (2,697 LOC) | Pi targets web/mobile/Cloudflare Workers/hot-reload plugins; Pike's core strength is a single-machine, single-binary, single-threaded `epoll`, append-only JSONL zero-daemon runtime ([ADR-0001](../adr/0001-single-threaded-epoll-coroutines-and-offload-pool.md), [ADR-0007](../adr/0007-native-runtime-boundaries-and-multi-session-hosting.md)). **Borrow the orthogonal state-domain decomposition, never the distributed/transactional storage kernel.** |
| **97-file build-time generated model catalog + `pi.dev` remote catalog overlay** | `packages/ai/src/providers/` (97 files), `models.generated.ts`, `remote-catalog-provider.ts` | Contradicts [ADR-0008](../adr/0008-discovered-model-catalog-and-provider-credentials.md) (zero compiled-in model ID table, gateway-agnostic live `/models` discovery, explicit `unknown` semantics). |
| **Push-only event stream (`AgentEvent`) replacing a single `ReadModel` projection** | `packages/agent/src/types.ts:528-551`, `agent-loop.ts` | Contradicts [ADR-0002](../adr/0002-three-stage-message-model-and-single-read-model.md). Pike's `Apply(Base, Patches...) == Snapshot()` gives superior deterministic recovery and offline verification. |
| **Cross-platform compatibility layers (Windows/macOS/Browser/Workers) & runtime JSON Schema compiler (`pi-schema`)** | `packages/schema/` (4,852 LOC), `packages/tui/src/terminal.ts` Windows/Apple branches, `packages/codemode/src/{cloudflare,portable}.ts` | Pike is explicitly Linux-only (`CMakeLists.txt:22-24`) and leverages `epoll`/`eventfd`/`pidfd`/`signalfd` plus C++23 Glaze compile-time `Wire Struct` reflection ([ADR-0005](../adr/0005-agentic-ergonomics.md)). |
| **Gen-1 product monoliths in Pi** | `packages/coding-agent/src/core/agent-session.ts` (4,612 LOC), `modes/interactive/interactive-mode.ts` (7,452 LOC), `packages/ai/src/compat.ts` | Legacy patterns that the Gen-2 Pi architecture is migrating away from; Pike should avoid replicating them. |

---

## 5. Priority Focus Areas for `/improve-codebase-architecture`

Ranked by architectural clarity leverage (blast radius × cognitive noise reduction / risk):

### Focus Area 1 (Highest Leverage): Decompose `pike_tools`'s 4 Heterogeneous Subsystems
- **Scope**: `CMakeLists.txt:68-74`, `include/pike/tools/*`, `src/tools/*` (59 files / 26,745 LOC), `include/pike/session/SessionMcpAttachment.hpp`, `src/session/SessionMcpAttachment.cpp`, `src/cli/McpCommand.cpp`.
- **Core Question**: Extract **MCP protocol/transport/OAuth/config** (7,098 LOC) and **QuickJS Codemode sandbox** (5,726 LOC) into independent CMake static modules (`pike_mcp`, `pike_codemode`) behind narrow registration and nested-dispatch seams so `Tool Pipeline` and built-in kernels drop `pike_config` and `qjs` completely, inverting `McpHost`'s concrete dependency on `ToolPipeline&`.
- **Clarity Gain**: Eliminates the largest flat 26.7k-LOC catch-all in the repo, giving MCP, Codemode, and built-in tools orthogonal dependency graphs and fast incremental loops.

### Focus Area 2 (Highest Leverage): Split `pike_tui` into a Domain-Free Terminal Engine and Decomposed Interactive App
- **Scope**: `src/tui/` (58 files / 33,028 LOC), especially `TuiController.hpp` (465) + `TuiController.cpp` (1,960) + `TuiCommands.cpp` (1,893) + `TuiRender.cpp` (897) + `TuiNavigation.cpp` (478) + `TuiProviders.cpp` (436) + `OverlayController.{hpp,cpp}` (1,784).
- **Core Question**:
  1. Extract the 27 domain-agnostic terminal/input/Unicode/Markdown/differential-rendering files (11,227 LOC) into a compiler-isolated module (`pike_term`, depending only on `pike_support` + `md4c`) with zero `pike_session`/`pike_frontend`/`pike_config` leakage.
  2. Replace the 865-LOC centralized `OverlayController.hpp` state table and 29-method `OverlayHost` virtual callback bag with self-contained overlay modules, decomposing `TuiController` into focused input, command, transcript/dock, and host-I/O collaborators while keeping `TuiSession` + `TerminalPort` (ADR-0011) intact.
- **Clarity Gain**: Breaks up the largest class (5,664 LOC) and largest static library (33,028 LOC) without touching the public TUI test seam.

### Focus Area 3 (High Leverage — Specified in `#84`): Unify the Model & Provider Control Plane into One Deep `Model Runtime`
- **Scope**: `include/pike/ai/ProviderAdapter.hpp`, `src/ai/ProviderAdapters.cpp` (1,617 LOC), `include/pike/ai/ModelRouter.hpp`, `src/frontend/SessionChannel.cpp` (`ConfiguredRouterAdapter`, `BuildRouterConfig`, duplicate `ExtractKnownProviderPrefix`, `EnsureExecCatalogReadyImpl`, `ReloadProvidersConfig`), `src/frontend/ProviderManager.cpp` (`BuildCatalogConfig`), `src/tui/TuiProviders.cpp`, `src/cli/JsonEventStream.cpp:102-145`.
- **Core Question**: Collapse model routing, `Model Catalog`, `Provider Credential Store`, onboarding probes, stream idle-timeout enforcement, and protocol dispatch into a single concrete `pike::ai::ModelRuntime` (with `PRIVATE pike_config`, 4 private protocol translation units, `SseParser` in `pike_support`, `HttpRequest::record_trace`, and `std::optional<ProviderProtocol>`), deleting `ConfiguredRouterAdapter`, `ProviderManager`, duplicate bridges, and TUI's second `HttpClient`.
- **Clarity Gain**: Eliminates a live protocol-fallback bug and converges a 4-layer split onto one deep module with zero outer virtual inheritance.

### Focus Area 4 (High Leverage): Decompose `SessionCoordinator` and Evict TUI State from `Headless Core`
- **Scope**: `include/pike/session/{SessionCoordinator.hpp,SessionCommand.hpp,ReadModel.hpp}`, `src/session/{SessionCoordinatorImpl.hpp,SessionCoordinator.cpp,SessionLifecycleOps.cpp,SessionResourceSync.cpp,PromptRun.cpp}`.
- **Core Question**:
  1. Reorganize `ReadModelBase`'s 40+ flat fields into orthogonal domain substructs (identity, conversation, live run, queue, workspace/MCP) and evaluate moving pure UI state (`ReadTheme`, `ReadKeybindings`, `TuiSettings`) out of `pike_session`.
  2. Split `SessionCoordinator::Impl` into focused internal collaborators (store lifecycle, workspace/resource sync, user-bash runner, prompt-run controller) and replace its escaped `shared_ptr<bool>` cancel flags with `CancelSlot`/`CancelToken`.
- **Clarity Gain**: Restores `pike_session` to a crisp conversation and persistence core with lower cognitive load and regression surface.

### Focus Area 5 (Medium-High Leverage): Slim `SessionChannel` and Eliminate Cross-Layer `::setenv` Side Channels
- **Scope**: `include/pike/frontend/SessionChannel.hpp`, `src/frontend/SessionChannel.cpp` (1,732 LOC), `src/app/main.cpp:91-118`, `src/cli/HeadlessRuntime.hpp:188-201`, `include/pike/config/AgentPaths.hpp`.
- **Core Question**: Pass immutable `AgentPaths`, offline flags, and explicit `HttpClient` proxy settings by value instead of mutating process-global `ALL_PROXY` / `PIKE_AGENT_DIR` / `PIKE_OFFLINE` via `::setenv`, and separate startup assembly from `SessionChannel` so multiple isolated instances can coexist safely in one process.
- **Clarity Gain**: Eliminates global-environment coupling and removes 7–13 `ScopedEnv` guards per test across frontend and TUI suites.

### Focus Area 6 (Medium Leverage): Separate TUI Preferences from `pike_config::Settings` and Consolidate Coroutine Bridging
- **Scope**: `include/pike/config/Settings.hpp`, `src/config/Settings.cpp` (1,076 LOC), `include/pike/ai/ProviderAdapter.hpp:27-80`, `src/tools/ToolPipelineImpl.hpp:56-196`, `include/pike/support/Task.hpp`.
- **Core Question**: Separate headless core runtime settings from `pike_tui`-owned UI preferences (`tui` section in `config.json`), and hoist the duplicated ~270-LOC `StreamAwaiter`/`AsyncOpAwaiter` coroutine bridge into one canonical `pike_support` primitive.
- **Clarity Gain**: Stops UI preference tweaks from rippling through `pike_config` and `pike_session`, and deletes duplicated async lifecycle boilerplate.

### Focus Area 7 (Force Multiplier): Upgrade Architecture Guardrails with Header-Fanout / Sub-Module Budgets
- **Scope**: `scripts/check_architecture_rules.py`, `cmake/ArchitectureBoundary.cmake`, `include/pike/**`, `src/cli/RpcMode.cpp`.
- **Core Question**: Modeled after `scripts/check-entry-graphs.mjs` in Pi, add intra-layer subdomain dependency rules and public-header transitive-fanout caps, broaden `shared_bool_liveness_guard` to catch all `shared_ptr<bool>` async state flags, and evaluate splitting `RpcMode.cpp`'s 74-line all-optional `RequestWire` into per-command `Wire Struct`s.
- **Clarity Gain**: Locks every architectural deepening permanently in CI so future agent iterations cannot erode module seams.
