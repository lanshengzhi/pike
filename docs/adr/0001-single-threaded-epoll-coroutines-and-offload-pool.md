# Single-Threaded Epoll Reactor, Coroutines, and Controlled Offload

Status: accepted

## Context

A coding-agent runtime multiplexes concurrent model streams, MCP servers, interactive PTY subprocesses, LSP bridges, multi-session subagents, and terminal/socket clients while requiring deterministic state replay and `-fno-exceptions -fno-rtti` compilation. General shared-state multi-threading introduces lock-ordering hazards and non-deterministic interleavings across session state, whereas running heavy pure-value CPU or disk work directly on the I/O reactor stalls streaming and UI responsiveness.

## Decision

1. **Single-threaded `epoll` state machine + C++23 `Task<T>` coroutines:** All I/O, session, tool, and protocol state machines run lock-free on a single-threaded Linux `epoll` `EventLoop`, composed via zero-exception C++23 coroutines (`pike::Task<T>`) with symmetric transfer and cooperative `CancelToken` teardown. Nested `EventLoop::RunUntil` pumping is banned across core layers (`pike_support` outside `EventLoop` and `HttpClient::Send`, `pike_config`, `pike_ai`, `pike_code_intel`, `pike_tools`, and `pike_session`).
2. **Controlled `OffloadPool` via `eventfd`:** Standard threading primitives (`<thread>`, `<mutex>`, `<condition_variable>`) are confined strictly to `src/support/OffloadPool.cpp`. Pure-value closures execute off the reactor thread and resume awaiting coroutines on the `EventLoop` via `eventfd` (`OffloadPool::CreateInline` executes inline with zero threads in deterministic tests).
3. **Reactor-owned subprocesses & Linux sandboxing:** All child process spawning is confined to `ProcDriver` (`pidfd` + non-blocking pipes/PTYs) with pre-exec Linux isolation (`PR_SET_NO_NEW_PRIVS`, resource limits, best-effort unprivileged namespaces, `Landlock`, and protected repository/credential paths), suspendable `PolicyGate` authorization, and Git shadow-index workspace checkpoints (`WorkspaceSnapshotter`).
4. **Standalone native boundaries:** `pike_ai` streams directly to native provider protocols behind `ModelRouter` and an offline catalog; `SqliteSessionStore` persists branched session histories and FTS5 indexes in SQLite WAL under XDG directories with `snake_case` `Wire Struct` contracts; `WorkspaceEngine` hosts root and bounded-depth subagent sessions (`explore`, `worker`, `reviewer`); and frontends attach over `SessionChannel` or standard ACP JSON-RPC 2.0 (`pike acp`, `pike daemon`) with no embedded scripting runtime.

## Considered Options

- **Shared-state multi-threading across session and tool layers.** Rejected: sacrifices deterministic replay and requires pervasive synchronization across cancellation and history commits.
- **Nested reactor event-loop pumping inside synchronous call stacks.** Rejected: creates re-entrancy hazards across multiplexed streams and breaks structured coroutine cancellation.

## Consequences

`scripts/check_architecture_rules.py` mechanically enforces single-threaded header/symbol confinement to `OffloadPool.cpp`, `ProcDriver`-only subprocess spawning, the core-layer `RunUntil` ban, third-party header confinement to `.cpp` files, and the acyclic module graph.
