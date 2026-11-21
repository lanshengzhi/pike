# Reactor-Native Asynchronous Core and Scoped Nested Event Pump

Status: accepted (refines [ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md))

## Context

[ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md) placed all I/O on a single-threaded Linux `epoll` `EventLoop` and introduced a bounded nested event pump (`EventLoop::RunUntil`) specifically so synchronous guest code inside the QuickJS-ng Codemode sandbox could await asynchronous host tools.

Over the tracer-bullet milestones, `EventLoop::RunUntil` spread across internal boundaries as a general synchronous calling convention: `MagpieGateway::Stream`, `ToolPipeline::Execute`, `DynamicTool::handler`, `McpStdioClient::CallTool`, `McpHttpClient::CallTool`, and `SessionCoordinator::Submit` all pump `RunUntil` internally on the call stack. Under full `pi` alignment ([ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md)), this creates three structural blockers:

1. **Codemode cannot invoke MCP tools.** `ToolPipeline` explicitly rejects calling dynamic (MCP) tools from `CodemodeSandbox` because each MCP handler enters its own nested `RunUntil` with an independent deadline, preventing the sandbox from running concurrent calls (`Promise.allSettled`) under a single wall-time budget.
2. **RPC mode cannot accept concurrent commands during an active run.** In `--mode rpc`, `prompt` returns immediately after admission while stdin remains live for concurrent `abort`, `steer`, `follow_up`, `get_state`, and `set_model` commands. A synchronous `SessionCoordinator::Submit` pinned inside `RunUntil` blocks the outer event loop from dispatching commands cleanly without re-entrant stack traps.
3. **Uniform cancellation is incomplete.** `ToolPipeline::CancelActive()` currently cancels only subprocess handles (`ProcDriver`), leaving in-flight `CodemodeSandbox` scripts and pending MCP exchanges uncancelled until their deadlines expire.

## Decision

Preserve [ADR-0001](./0001-single-threaded-epoll-reactor-and-nested-pump.md)'s single-threaded, lock-free `epoll` `EventLoop` (Engineering Rule 3), and restrict `EventLoop::RunUntil` strictly to **outer and sandbox boundaries**:

1. **Permitted `RunUntil` call sites.** Only two boundaries may invoke `EventLoop::RunUntil`:
   - the QuickJS-ng host bridge inside `CodemodeSandbox` (bridging JS promises/host calls onto the single reactor thread under the sandbox's bounded deadline and depth guard), and
   - top-level process or test drivers (`--print` / `--mode json` CLI entry points, one-shot commands like `pike mcp list`, and unit/E2E test harnesses).
2. **Reactor-native core layers.** `pike_ai` (`ProviderAdapter`), `pike_tools` (`ToolPipeline`, `DynamicTool`, `McpPeer`, `McpStdioClient`, `McpHttpClient`), and `pike_session` (`SessionCoordinator`, `PromptRun`) must operate as non-blocking state machines driven directly by the top-level `EventLoop`, returning immediately on admission and completing via callbacks/handles.
3. **Unified cancellation handles.** Every in-flight asynchronous operation (gateway SSE stream, `bash` subprocess, `CodemodeSandbox` execution plus all of its pending nested host calls, and direct MCP tool/resource calls) registers a cancellable handle with its owner so an operator `Interrupt` (`SessionCommand::InterruptRun` / `ToolPipeline::CancelActive()`) aborts active work immediately and deterministically on the same reactor tick.

## Considered options

- **Keep internal `RunUntil` loops and poll stdin inside nested pumps for RPC.** Rejected: deepens re-entrant C++ call stacks, risks stack-unwinding order bugs across nested `abort`/`switch_session` transitions, and still cannot enforce a unified timeout/cancellation budget across concurrent Codemode MCP calls.
- **Introduce worker threads for MCP or Codemode.** Rejected: violates Engineering Rule 3 (single-threaded determinism) and introduces locks, race conditions, and non-deterministic scheduling.

## Consequences

- `DynamicTool` and MCP clients (`McpPeer`, `McpStdioClient`, `McpHttpClient`) move to a non-blocking start/cancel/complete interface, unlocking concurrent `Promise.allSettled` calls to both built-in and MCP tools from `CodemodeSandbox`.
- `SessionCoordinator::Submit` returns immediately upon command admission; `--mode rpc` and the interactive TUI drive a single flat `EventLoop::Run()` loop without re-entrant coordinator frames.
- `PrintMode` and `--mode json` keep simple top-level `EventLoop::RunUntil` loops waiting for the `Settled` Read Model state.
- `scripts/check_architecture_rules.py` can later enforce a mechanical ban on `RunUntil` inside `src/ai/`, `src/session/`, and `src/tools/` (excluding `CodemodeSandbox.cpp`) once the migration completes.
