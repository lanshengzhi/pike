# Zero-Legacy Linux Coding Engine Architecture

Status: accepted (supersedes [ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md), [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md), [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md), [ADR-0009](./0009-pi-jsonl-v3-session-format.md), [ADR-0011](./0011-local-model-gateway-contract.md), [ADR-0012](./0012-reactor-native-async-core-and-scoped-nested-pump.md), and [ADR-0013](./0013-pi-schema-snapshot-and-parity-manifest.md))

## Context

Pike previously constrained its configuration, storage format, tool surface, and release verification to external `pi` parity (`spec/pi/`, camelCase `settings.json`, JSONL v3 session files, and an embedded QuickJS-ng `Codemode` sandbox), while routing production inference exclusively through a local `magpie` gateway process.

That coupling imposed four structural costs:

1. **Nested reactor pumping:** Embedded QuickJS-ng `Codemode` was the sole reason core tool execution required nested `EventLoop::RunUntil` stack frames ([ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md), [ADR-0012](./0012-reactor-native-async-core-and-scoped-nested-pump.md)), complicating cancellation and re-entrancy across MCP and session boundaries.
2. **External parity drag:** Maintaining pinned `pi` JSON schemas, exhaustive parity manifests ([ADR-0013](./0013-pi-schema-snapshot-and-parity-manifest.md)), pre-trust `sessionDir` shims, and 45+ camelCase UI/session settings coupled core engine evolution to another product's UX surface.
3. **Storage & daemon ceilings:** Append-only per-file JSONL v3 directory scans ([ADR-0009](./0009-pi-jsonl-v3-session-format.md)) lack ACID multi-session indexing and cross-session full-text search, while requiring an external `magpie` daemon ([ADR-0011](./0011-local-model-gateway-contract.md)) prevented standalone deployment and direct provider prompt-cache control.
4. **Blocking CPU/disk work on the reactor:** Banning all worker threads forced heavy pure-value work (large diffs, image transcoding, analytical queries) onto the `epoll` thread, while banning `<coroutine>` forced hand-rolled callback state machines across multi-step async flows.

## Decision

Make a clean break from `pi` parity and establish Pike as a standalone, Linux-native C++23 coding-agent engine (`-fno-exceptions -fno-rtti` preserved across all targets):

1. **Purge `pi` parity & QuickJS `Codemode`:** Delete `spec/pi/`, `check_pi_parity.py`, QuickJS-ng, and all `Codemode` plumbing. MCP tools expose `deferred` (default, discoverable on demand via `tool_search`), `direct`, or `hidden`.
2. **Single-threaded `epoll` state machine + C++23 `Task<T>` + `CancelToken`:** Keep all session, tool, and protocol state machines lock-free on the single-threaded `epoll` `EventLoop`, composed via zero-exception C++23 coroutines (`pike::Task<T>`, `pike::Sleep`, `pike::WhenAll`) with symmetric transfer and RAII `CancelToken` propagation. `EventLoop::RunUntil` is banned across `src/support/` (outside `EventLoop` and `HttpClient::Send`), `src/config/`, `src/ai/`, `src/tools/`, and `src/session/`.
3. **Controlled `OffloadPool` via `eventfd`:** Confine `<thread>`, `<mutex>`, and `<condition_variable>` strictly to `src/support/OffloadPool.cpp` (enforced by `scripts/check_architecture_rules.py`). Pure value closures execute off the reactor thread and post completions back via `eventfd` (with `OffloadPool::CreateInline` providing zero-thread deterministic execution in unit tests).
4. **XDG directory separation & snake_case `config.json`:** Replace `~/.pike/agent/settings.json` with Linux XDG directories (`$XDG_CONFIG_HOME/pike/config.json`, `$XDG_DATA_HOME/pike/`, `$XDG_STATE_HOME/pike/`, `$XDG_RUNTIME_DIR/pike/`) and a declarative `snake_case` `glaze` `Wire Struct` separating engine settings from nested `tui` presentation settings, with zero legacy migration shims.
5. **Zero-daemon native multi-provider AI (`pike_ai`):** Retire `MagpieGateway` completely. `pike_ai` depends strictly on `pike_support` and streams directly to native provider protocols (`AnthropicAdapter`, `OpenAiResponsesAdapter`, `GeminiAdapter`, `OpenAiCompatAdapter`) behind `ModelRouter` and an offline `BuiltinCatalog`, resolving API keys lazily at stream admission (`ProviderAdapter::Stream` coroutine with `CancelToken` and RAII teardown).
6. **Cache-monotonic `ContextCompiler` & coroutine `PromptRun` (`pike_session`):** Freeze Turn 1 system instructions and tool declarations in `SessionGenesisRecord`, append mid-session reloads and `tool_search` promotions via `RuntimeContextDeltaRecord` (`<system_reminder>` blocks + tail-appended tools), emit explicit `CachePlan` breakpoints, deterministically mask stale tool outputs (`> 2048` bytes outside `keep_recent_tokens`), and execute `PromptRun` as a linear `pike::Task<void>` coroutine over `ProviderAdapter::Stream` and `ToolPipeline::ExecuteBatch`.
7. **ACID SQLite WAL `SqliteSessionStore` & `session_search`:** Replace per-file JSONL v3 `Journal*` and HTML export with an embedded SQLite WAL store (`<data_dir>/pike.db`, `<sqlite3.h>` confined to `.cpp` files) indexing branched DAG `records`, `sessions`, and FTS5 `records_fts`, paired with a built-in read-only `session_search` tool and portable `pike_session_v1` JSONL export/import.

## Considered options

- **Retain `pi` compatibility shims alongside the new architecture.** Rejected: dual config/schema paths violate [ADR-0005](./0005-agentic-ergonomics.md) Prior Alignment and Low Edit Friction.
- **Introduce general multi-threaded shared-state concurrency across core modules.** Rejected: keeping all mutable session, protocol, and UI state on the single `epoll` reactor preserves deterministic replay and eliminates data races outside the isolated value-closure `OffloadPool`.

## Consequences

- `scripts/check_architecture_rules.py` mechanically enforces header hygiene (`<sqlite3.h>` excluded from `include/`), `RunUntil` bans across core layers, and strict confinement of standard threading primitives to `src/support/OffloadPool.cpp`.
- Existing [ADR-0004](./0004-three-stage-message-model-and-single-read-model.md) (`ConversationRecord` / `ContextCompiler` / `InferenceRequest` separation and `SessionCommand` / `ReadModel` boundary), [ADR-0005](./0005-agentic-ergonomics.md), [ADR-0007](./0007-cancellation-first-class-terminal-outcome.md), and [ADR-0010](./0010-line-buffered-differential-terminal-renderer.md) remain in force.
