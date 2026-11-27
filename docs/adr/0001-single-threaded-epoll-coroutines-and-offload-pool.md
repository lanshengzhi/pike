# Single-Threaded Epoll Reactor, Coroutines, and Controlled Offload

Status: accepted

## Context

A coding-agent runtime multiplexes concurrent model streams, MCP servers, interactive PTY subprocesses, multi-session subagents, and terminal/socket clients while requiring deterministic state replay and `-fno-exceptions -fno-rtti` compilation. General shared-state multi-threading introduces lock-ordering hazards and non-deterministic interleavings across session state, whereas running heavy pure-value CPU or disk work directly on the I/O reactor stalls streaming and UI responsiveness.

## Decision

1. **Single-threaded `epoll` state machine + C++23 `Task<T>` coroutines:** All I/O, session, tool, and protocol state machines run lock-free on a single-threaded Linux `epoll` `EventLoop`, composed via zero-exception C++23 coroutines (`pike::Task<T>`) with symmetric transfer, captureless coroutine lambdas (C++ Core Guidelines CP.51), re-entrant self-cancellation safety, and cooperative `CancelToken` teardown. `EventLoop::RunUntil` is a strictly non-reentrant outer pump confined to outer CLI/frontend startup and test entry points (any re-entrant `RunUntil` inside an active pump fails closed with `ErrorCode::kRecursionLimitExceeded`); core layers (`pike_support` outside `EventLoop`, `pike_config`, `pike_ai`, `pike_code_intel`, `pike_tools`, and `pike_session`) compose async work via `co_await`.
2. **Controlled `OffloadPool` via `eventfd`:** Standard threading primitives (`<thread>`, `<mutex>`, `<condition_variable>`) are confined strictly to `src/support/OffloadPool.cpp`. Pure-value closures (file reads/atomic writes, fallback searches, `SymbolIndex` scans, resource reloads, and snapshot file staging) execute off the reactor thread and resume awaiting coroutines on the `EventLoop` via `eventfd` (`OffloadPool::CreateInline` executes inline with zero threads in deterministic tests).
3. **Reactor-owned subprocesses (`ProcDriver`):** All non-blocking child process spawning and lifecycle management run through `ProcDriver` (`pidfd` + non-blocking pipes/PTYs) on the `EventLoop` (the sole exception is `TuiApp` invoking an interactive external editor while `RawTerminal` is suspended). Blocking wait/process syscalls (`sleep`, `poll`, `fork`, `waitpid`, `popen`, `system`) stay confined to `EventLoop` / `ProcDriver`.

## Considered Options

- **Shared-state multi-threading across session and tool layers.** Rejected: sacrifices deterministic replay and requires pervasive synchronization across cancellation and history commits.
- **Nested reactor event-loop pumping inside synchronous call stacks.** Rejected: creates re-entrancy hazards across multiplexed streams and breaks structured coroutine cancellation.

## Consequences

`scripts/check_architecture_rules.py` mechanically enforces single-threaded header/symbol confinement to `OffloadPool.cpp`, `ProcDriver`-only subprocess spawning, blocking-wait confinement to `EventLoop`, the core-layer `RunUntil` ban, captureless coroutine lambdas, third-party header confinement to `.cpp` files, and the acyclic module graph. Sandboxing/checkpoint boundaries live in [ADR-0006](./0006-linux-sandboxing-policy-gate-and-workspace-checkpoints.md), and standalone runtime/multi-session hosting boundaries live in [ADR-0007](./0007-native-runtime-boundaries-and-multi-session-hosting.md).
