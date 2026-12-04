# Public Seam Testing and Zero Private Test Includes

Status: accepted

## Context

`pike_tests` historically added every `src/<module>` directory as a `PRIVATE` include path in `CMakeLists.txt`. Over time, more than half of the test suite grew directly coupled to private internal headers (`src/tools/Bash*.hpp`, `src/tools/Mcp*.hpp`, `src/session/ConversationHistory.hpp`, `src/session/JsonlSessionStore.hpp`, and 21 private headers under `src/tui/`). Refactoring internal structure broke dozens of white-box tests even when observable behavior was unchanged, and production code accumulated test-only hooks (such as raw `ConversationHistory&` constructors and synthetic stage callbacks).

## Decision

1. **Zero `src/` includes in `tests/` (compiler-enforced, no allowlist):** Remove every `src/*` include directory from `pike_tests` in `CMakeLists.txt`. Tests may include only public headers under `include/pike/` and test helpers under `tests/`. `scripts/check_architecture_rules.py` enforces both the `CMakeLists.txt` restriction and a ban on relative `#include "../src/..."` paths from `tests/`.
2. **One primary public seam per deep module:** Every behavioral capability is verified once at the deepest module that owns it, strictly through its public interface:
   - `pike_support`: `EventLoop`, `ProcDriver`, `HttpClient`, `OffloadPool`, `SseParser`, `Task`, `Result`, and utility primitives.
   - `pike_ai`: `ModelRuntime` (`Open`, `FromConfig`, `CreateMock`, and its `Inference()`, `Catalog()`, `Providers()` facets) plus pure value helpers (`ModelResolver`, `ProviderTypes`, `Thinking`, `ModelInfo`). Internal wire-protocol adapters, catalog storage/parsing, and `OpenAiStreamDecoder` stay private under `src/ai/`.
   - `pike_config`: configuration, `ProjectTrust`, `ProviderCredentialStore`, `ResourceLoader`.
   - `pike_tools`: `ToolPipeline` and `McpHost` (plus `McpConfig`). Internal pipeline stages (`BashPrepare`, `BashRender`, `BashSanitizer`, `BashSpill`, `ReadKernel`, `UnifiedDiff`, `McpPeer`, `McpProtocol`) have no standalone unit tests.
   - `pike_session`: `SessionCoordinator::Open(..., SessionOpenSpec)`, `SessionDirectory`, `SessionMcpAttachment`, and `ReadModel`. Context compilation, compaction, and streaming concurrency are observed through `ModelRuntime::CreateMock(...)` (`Inference().RecordedRequests()` and `MockStreamHook`); persistence and corruption recovery are observed by reopening via `SessionCoordinator::Open` or `SessionDirectory`, never by calling private store readers.
   - `pike_frontend`: `SessionChannel` (cross-module RAII wiring, trust, `Models()`, `Submit()`, `Subscribe()`, `Snapshot()`, and MCP attachment only).
   - `pike_cli`: CLI commands, `PrintMode`, and `RpcMode` (arguments, exit codes, wire contracts, and end-to-end smoke checks).
   - `pike_tui`: a minimal pimpl `TuiSession` injecting a `Terminal Port` (raw ANSI byte output including OSC 52 clipboard writes, dimension query, async clipboard reading, external editor, keep-awake, notification, process suspension, and exit callbacks) shared by both production `RunTui` (POSIX adapter) and test-side `VirtualTerminal`, a lightweight `RenderScheduler` (`include/pike/tui/RenderScheduler.hpp`) for deterministic clock-injected frame-pacing tests, and a small set of real PTY smoke tests through `RunTui`.
3. **Real OS resources; thin doubles only at true external boundaries:** Tests use real `TempDir` filesystems, real child shells, real `EventLoop` epoll/timers, real `LoopbackHttpServer` sockets, and real JSONL persistence. Doubles exist only at external or non-deterministic system boundaries (`ModelRuntime::CreateMock`, fake MCP server processes, `OffloadPool::CreateInline`, and `TerminalPort`). Zero mocks of internal collaborators.
4. **Specification-style tests and contract-level assertions:** Each test reads as an independent capability specification (WHAT, not HOW). Assertions lock observable behavior and explicit machine contracts (`ErrorCode`, exit codes, `RunOutcome`, `ExecutionStop`, `PageStop`, wire schemas, visible screen state) without side-channel inspection, tautological constant checks, or brittle non-contract prose matching.

## Considered Options

- **Explicit allowlist of private headers in `check_architecture_rules.py`:** Rejected because allowlists inevitably grow, keep production modules coupled to internal decompositions, and encourage adding new stage-level white-box tests.
- **Pure black-box PTY testing for all TUI behavior (no `TuiSession` / `TerminalPort`):** Rejected because spawning real PTY subprocesses for every editor, overlay, and rendering interaction slows the verification loop and makes host callbacks (clipboard, external editor, keep-awake, notifications) cumbersome to verify deterministically.
- **Outer-binary-only E2E testing (dropping library-level seams):** Rejected because low-level Linux epoll/process-group semantics, provider protocol decoders, tool pipelines, and session concurrency are cleanly isolated deep modules that deserve millisecond feedback at their own public seams.

## Consequences

- Any internal restructuring inside `src/<module>/` can proceed freely without breaking compilation or tests as long as public behavior is preserved.
- Production code sheds test-only seams (such as `SessionCoordinator`'s legacy `ConversationHistory&` constructor and synthetic stage callbacks).
- `pike_tui` exposes narrow public headers (`include/pike/tui/TuiSession.hpp` and `include/pike/tui/RenderScheduler.hpp`) for headless interactive hosting and deterministic scheduling tests while keeping all internal TUI headers private.
