# Pike v1 Minimal Tool-Orchestration Codemode Feasibility Research

> **Scope**: Primary-source-only engineering assessment (upstream `quickjs-ng/quickjs` repository and C API, Pike source code / CMake / ADRs / architecture rules, and local `pi` and `opencode` source implementations) evaluating the feasibility, architectural constraints, engineering pitfalls, and design trade-offs of adding a **v1 minimal tool-orchestration `codemode` tool** to Pike (Linux-native C++23, `-fno-exceptions -fno-rtti`, single-threaded `epoll` reactor).
>
> **Status**: Primary-source research note (open design decisions listed in Section 5 have been settled into `GLOSSARY.md` and [ADR-0012](../adr/0012-process-isolated-quickjs-codemode-sandbox.md)).

---

## Executive Summary and High-Impact Findings

Overall conclusion: **Implementing a v1 minimal tool-orchestration `codemode` tool in Pike using QuickJS-ng is fully feasible**, and Pike's existing foundations (`ProcDriver`, `OffloadPool`, `ToolPipeline`, `Session Genesis`, `Runtime Context Delta`, `Output Spill`, `ToolExposure::kModelOnly`, and `Read Model`) already cover most of the required plumbing. Primary-source inspection surfaced **6 critical architectural findings** that must be addressed up front:

1. **Architecture-rule token ban (`scripts/check_architecture_rules.py`)**: `legacy_debt_tokens` (`scripts/check_architecture_rules.py:820-846`) previously banned `codemode` and `quickjs` (case-insensitive) across all `include/`, `src/`, `tests/`, `docs/**/*.md`, `CMakeLists.txt`, `cmake/*.cmake`, and `.github/*.yml`. Those two tokens must be explicitly lifted from `legacy_debt_tokens` before merging codemode docs or code.
2. **`ProcDriver` already provides full-duplex non-blocking pipes with zero driver gaps**: `ProcDriver::SpawnConfig` already supports `stdin_pipe`, `retain_output = false` (unbounded streaming frame delivery), `merge_stderr = false` (strict stdout/stderr separation), `WriteStdin` (with `WriteNoSigpipe`), `SetStdinWritableCallback` (`EPOLLOUT` backpressure), `CloseStdin`, `setsid()` + `PR_SET_PDEATHSIG(SIGKILL)`, and non-blocking `pidfd` reaping (`include/pike/support/ProcDriver.hpp:82-200`, `src/support/ProcDriver.cpp:685-990`), already proven in production by `McpStdioClient`.
3. **Four real gaps in `ToolPipeline` nested re-entrancy**: Although `active_batches` already holds multiple concurrent batches, re-entering `ExecuteBatch` directly causes: (a) nested calls firing the top-level `ExecutionObserver`, inserting orphan entries into `ReadModelBase::active_tools` and `JsonEventStream::active_tools_in_flight` that never receive `ToolCompleted`; (b) `Validate()` not enforcing `IsActiveTool()` or `ToolExposure::kModelOnly` to prevent recursion; (c) concurrent nested calls bypassing `BuildBatchSchedule`'s in-batch write serialization with no unified concurrency cap; and (d) built-in `bash` / `read` `ToolOutcome::structured_json` storing **body-free UI metadata** (`BashDetailsWire` / `TextStructuredWire`), which cannot be passed straight to JS as a tool's programmatic return value.
4. **Blocking on nested calls inside `OffloadPool` deadlocks**: `OffloadPool` defaults to 2 worker threads (`include/pike/support/OffloadPool.hpp:44-45`) shared with built-in `read`/`write`/`edit`/`ls` (`src/tools/ToolPipeline.cpp:846-890`). Blocking an `OffloadPool` thread while awaiting nested tool results exhausts the pool, deadlocks, and breaks `OffloadPool::CreateInline` deterministic tests. Execution must therefore use either a **`ProcDriver`-isolated worker process** (recommended) or a non-blocking step-driven state machine.
5. **Self-exec offline unit-test trap (`tests/test_main.cpp`)**: `tests/test_main.cpp:1-2` uses `DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`, so `/proc/self/exe` inside `pike_tests` resolves to `pike_tests` rather than `pike`; meanwhile `CMakeLists.txt:162-164` deliberately decouples `pike_tests` from building `pike`. Under a `ProcDriver` self-exec worker design, `tests/test_main.cpp` needs a ~10-line custom `main()` dispatching the internal worker flag (or a separate `pike_codemode_worker` binary must be introduced).
6. **Explicit boundary conflict with ADR-0007**: ADR-0007 rejected an "embedded scripting runtime (e.g. JS/Lua VM) for extensions." Introducing a confined, model-facing tool-orchestration sandbox requires explicitly clarifying ADR-0007 and recording a companion ADR (ADR-0012).

---

## 1. QuickJS-ng Integration Feasibility in Pike

### 1.1 Upstream `quickjs-ng/quickjs` Version, License, and CMake Build Facts

Verified against the official upstream repository [`https://github.com/quickjs-ng/quickjs`](https://github.com/quickjs-ng/quickjs), its [`releases`](https://github.com/quickjs-ng/quickjs/releases), and its root `CMakeLists.txt`:

| Aspect | Primary-Source Finding | Source |
| :--- | :--- | :--- |
| Latest stable release tag | `v0.18.0` (released Nov 2026, actively maintained) | [quickjs-ng/quickjs/releases](https://github.com/quickjs-ng/quickjs/releases) |
| License | Core engine is **MIT**; Unicode tables (e.g., `libunicode-table.h`) carry **Unicode-3.0**; distros (Fedora/vcpkg/Arch) tag it `MIT AND Unicode-3.0` — fully compatible with static linking in Pike | [quickjs-ng/quickjs](https://github.com/quickjs-ng/quickjs) |
| Static library target name | `add_library(qjs ${qjs_sources})` (target `qjs`, controlled by standard `BUILD_SHARED_LIBS=OFF`) | Upstream `CMakeLists.txt` |
| Key CMake options | `BUILD_SHARED_LIBS` (default `OFF`), `QJS_BUILD_LIBC`, `QJS_BUILD_EXAMPLES`, `QJS_BUILD_CLI_STATIC`, `QJS_ENABLE_ASAN`, `QJS_ENABLE_UBSAN` | Upstream `CMakeLists.txt` |
| C language standard | `set(CMAKE_C_STANDARD 11)` with `set(CMAKE_C_EXTENSIONS ON)` (uses GNU extensions such as computed goto and 64-bit `__int128`) | Upstream `CMakeLists.txt` |

### 1.2 Pike Dependency Wiring and CMake Preset Compatibility

Cross-checked against Pike's `CMakeLists.txt`, `cmake/Dependencies.cmake`, `cmake/CompilerOptions.cmake`, and `CMakePresets.json`:

1. **Immutable tag-keyed cache via `pike_declare_dependency` (following `md4c`)**:
   - `cmake/Dependencies.cmake:209-264` defines `pike_declare_dependency`, sharing immutable `<FETCHCONTENT_BASE_DIR>/<name>-<safe_tag>-src` checkouts across worktrees via `.pike-configure.lock` and `.pike-fetchcontent-ready`, while isolating each build tree's `BINARY_DIR` (`${CMAKE_BINARY_DIR}/_deps/<name>-build`) and enforcing `BUILD_SHARED_LIBS OFF`.
   - Mirroring `md4c` (`cmake/Dependencies.cmake:306-317`), QuickJS-ng integrates cleanly:
     ```cmake
     set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
     set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
     pike_declare_dependency(
       quickjs
       GIT_REPOSITORY https://github.com/quickjs-ng/quickjs.git
       GIT_TAG        v0.18.0
       GIT_SHALLOW    TRUE
       SYSTEM
       EXCLUDE_FROM_ALL
     )
     FetchContent_MakeAvailable(quickjs)
     ```
   - `EXCLUDE_FROM_ALL` ensures only the `qjs` static library target referenced by `target_link_libraries(... PRIVATE qjs)` is built (skipping extraneous CLI/example targets); `SYSTEM` prevents third-party `<quickjs.h>` warnings from tripping Pike's `-Werror`.

2. **Compatibility with Pike compiler options and all 4 CMake presets**:
   - **`-fno-exceptions -fno-rtti`**: `cmake/CompilerOptions.cmake:5-8` guards both flags with `$<$<COMPILE_LANGUAGE:CXX>:...>`, applying strictly to C++ translation units and never to `qjs` C11 sources.
   - **C standard and extensions**: `CMakeLists.txt:20-28` enables `LANGUAGES C CXX` and sets `CMAKE_CXX_STANDARD 23` / `CMAKE_CXX_EXTENSIONS OFF` without restricting `CMAKE_C_EXTENSIONS`, matching QuickJS-ng's C11 + GNU extension requirement.
   - **Strict warning isolation**: `-Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Werror` live on the `INTERFACE` target `pike_compile_options` (`cmake/CompilerOptions.cmake:105-123`) and do not bleed into FetchContent's `qjs` target.
   - **`dev` (Clang Debug) and `gcc` (GCC Debug)**: `CMakePresets.json:10-30`; C11 + GNU extensions are first-class on both Clang and GCC for QuickJS-ng.
   - **`release` (Clang Full LTO + `-Oz`)**: `cmake/CompilerOptions.cmake:31-65` applies `-ffunction-sections -fdata-sections -fvisibility=hidden -fno-unwind-tables -Oz -flto=full` across all targets. For privately linked `qjs`, `-fvisibility=hidden` and `--gc-sections` allow stripping unused QuickJS symbols; full LTO link behavior and binary size delta (typically ~500–800 KiB before stripping) must be verified empirically when wiring `qjs`.
   - **`sanitize` (ASan + UBSan)**: `cmake/CompilerOptions.cmake:74-101` applies `-fsanitize=address -fno-sanitize-recover=address -fsanitize=undefined -fno-sanitize-recover=undefined` globally, including FetchContent dependencies. Although upstream `quickjs-ng` supports `QJS_ENABLE_ASAN` and `QJS_ENABLE_UBSAN`, two details must be validated empirically during integration:
     1. **Strict UBSan aborts**: IEEE 754 JS operations (e.g., `1 / 0 === Infinity`) or low-level bit shifts under `-fno-sanitize-recover=undefined` (such as `float-divide-by-zero`) must be checked to confirm upstream `__attribute__((no_sanitize(...)))` coverage or whether targeted sanitizer exclusions on `qjs` are needed.
     2. **ASan stack frame inflation**: ASan substantially enlarges C stack frames; `JS_SetMaxStackSize` must retain safe headroom under sanitize builds so deep JS recursion raises a catchable `RangeError` rather than overflowing the OS stack.

### 1.3 Pike Architecture Boundary and Static Rule Constraints

Verified against `cmake/ArchitectureBoundary.cmake` and `scripts/check_architecture_rules.py`:

| Rule Category | Constraint and Source Location | Implication for QuickJS-ng Integration |
| :--- | :--- | :--- |
| **Header Hygiene** | `ALLOWED_PUBLIC_THIRD_PARTY_HEADERS = frozenset()` (`scripts/check_architecture_rules.py:26-30, 190-202`) | `<quickjs.h>` must never appear under `include/pike/**/*.hpp`; confine it strictly to `.cpp` files under `src/`. |
| **Layer DAG** | `ArchitectureBoundary.cmake:73-81` synced 1:1 with `check_architecture_rules.py:122-132`; `pike_tools` may depend only on `pike_support`, `pike_config`, `pike_ai` | Linking `qjs` `PRIVATE` into `pike_tools` keeps `Headless Core` clean with zero frontend/TUI coupling and no DAG relaxation. |
| **Single-Threaded Confinement** | `<thread>`, `<mutex>`, `<condition_variable>` allowed only in `src/support/OffloadPool.cpp` (`check_architecture_rules.py:68-118, 205-231`) | QuickJS wrapper code must never spawn `std::thread` or use mutexes. |
| **Subprocess & Blocking Calls** | `fork`/`waitpid`/`popen`/`system` confined to `ProcDriver.cpp`/`TuiApp.cpp`; `sleep`/`poll`/`epoll_wait` confined to `EventLoop.cpp` (`check_architecture_rules.py:678-698`) | Host worker spawning must go exclusively through `ProcDriver` + `EventLoop`. Inside the isolated worker loop, avoid banned `poll()`/`sleep()` calls (use blocking `read()` on stdin, which is outside `blocking_wait`, or explicit architecture review). |
| **Raw Heap & FD Bans** | Bans raw `new`/`delete`/`malloc`/`free`/`close`/`fopen`/`fclose` (`check_architecture_rules.py:718-753`) | Wrap QuickJS C handles with RAII smart pointers using custom deleters (e.g., `std::unique_ptr<JSRuntime, decltype(&JS_FreeRuntime)>`) and use `pike::UniqueFd` for descriptors. |
| **Legacy Debt Tokens** | `legacy_debt_tokens` (`scripts/check_architecture_rules.py:820-846`) previously banned `codemode` and `quickjs` across source, tests, CMake, CI, and `docs/**/*.md` (`982, 999, 1017, 1037`) | Remove `codemode` and `quickjs` from `legacy_debt_tokens` (and update `scripts/test_architecture_rules.py`) when adopting codemode. |

### 1.4 Exact QuickJS-ng C APIs for a Confined Async Sandbox

Verified against upstream `quickjs-ng/quickjs` (`quickjs.h`, `quickjs.c`, `api-test.c`):

1. **Zero-capability context construction (`JS_NewContextRaw` + allowlisted intrinsics)**:
   - `JSRuntime *JS_NewRuntime(void)` creates an isolated runtime.
   - `JSContext *JS_NewContextRaw(JSRuntime *rt)` creates a blank context with no default globals, then selectively installs pure-JS intrinsics:
     - `JS_AddIntrinsicBaseObjects(ctx)` (`Object`, `Array`, `Function`, `Error`, `String`, `Number`, `Boolean`, `Math`, `Symbol`, `Reflect`, etc.)
     - `JS_AddIntrinsicDate(ctx)`
     - `JS_AddIntrinsicRegExpCompiler(ctx)` + `JS_AddIntrinsicRegExp(ctx)`
     - `JS_AddIntrinsicJSON(ctx)`
     - `JS_AddIntrinsicProxy(ctx)` (for near-match typo errors on `tools`)
     - `JS_AddIntrinsicMapSet(ctx)`
     - `JS_AddIntrinsicTypedArrays(ctx)`
     - `JS_AddIntrinsicPromise(ctx)`
     - `JS_AddIntrinsicBigInt(ctx)`
   - **Deliberately omitted**: omit `JS_AddIntrinsicWeakRef(ctx)` (avoids GC timing non-determinism), omit `JS_AddIntrinsicEval(ctx)` (disables dynamic `eval()` / `new Function()` while preserving C-side `JS_Eval` script loading), and **never link or initialize** `quickjs-libc` (`js_init_module_std`, `js_init_module_os`, `JS_SetModuleLoaderFunc`). This guarantees **zero filesystem, zero OS/environment, zero network, zero timers (`setTimeout`/`setInterval`), and zero ES module imports** at the VM level.
   - **Prelude prototype lockdown**: Following the `pi` prelude (`prelude-source.ts:58-139`), freeze `globalThis` and built-in prototypes before running user code (handling the JS "override mistake" on `constructor`/`name`/`message`/`toString`/`toJSON` via accessor descriptors) so scripts cannot tamper with `Array.prototype.toJSON` or `Promise.prototype.then` to corrupt host serialization.

2. **Resource and safety guardrails**:
   - `JS_SetMemoryLimit(JSRuntime *rt, size_t limit)`: caps the JS heap (e.g., `128 MiB`), raising `InternalError: out of memory` cleanly instead of triggering host OOM.
   - `JS_SetMaxStackSize(JSRuntime *rt, size_t stack_size)`: caps recursion depth (e.g., `512 KiB`), turning deep recursion into a catchable `RangeError`.
   - `JS_SetInterruptHandler(JSRuntime *rt, JSInterruptHandler *cb, void *opaque)`: periodically invoked inside QuickJS bytecode loops; returning non-zero throws an uncatchable interrupt exception to halt tight loops (`while (true) {}`), timeouts, or operator `Interrupt`.
   - `JS_SetHostPromiseRejectionTracker(JSRuntime *rt, JSHostPromiseRejectionTracker *cb, void *opaque)`: tracks unhandled rejections for diagnostics instead of silent drops.

3. **Async execution loop, Promise bridging, and deadlock detection**:
   - **Line-number-preserving wrapper**: Wrap script source as `(async () => {` + `code` + `\n})` and evaluate via `JS_Eval(ctx, wrapped, len, "codemode.js", JS_EVAL_TYPE_GLOBAL)`. Placing the prefix on line 1 with no leading newline (as in `pi` `vm.ts:323-327`) keeps 1-based stack trace line numbers aligned with the model's input.
   - **Host tool call bridge (`JS_NewPromiseCapability`)**:
     - When a script invokes `tools.<name>(args)`, serialize arguments to JSON, allocate a monotonic `call_id`, create a Promise with `JS_NewPromiseCapability(ctx, resolving_funcs)`, store `{resolving_funcs[0], resolving_funcs[1]}` in `pending_calls[call_id]`, emit a `call` frame to the host, and immediately return the Promise.
     - When the host replies with `result(call_id, ok, payload_json)`, pop `resolving_funcs`, parse JSON via `JS_ParseJSON` (or build an `Error` on rejection), invoke `JS_Call`, free the resolving references, and drain microtasks.
   - **Microtask draining and microtask-loop defense**:
     - Drain microtasks via `while (JS_IsJobPending(rt))` calling `JS_ExecutePendingJob(rt, &pctx)`.
     - **Critical pitfall** (identified in `pi` `vm.ts:12-16, 154, 242-250`): In microtask-only infinite loops (`while (true) await null;`), each job executes too few bytecode instructions to trigger QuickJS's bytecode-counted `JSInterruptHandler` promptly. The worker must therefore poll its interrupt/deadline check **every N jobs (e.g., `JOBS_PER_POLL = 50`)** inside the `JS_ExecutePendingJob` loop.
   - **Unsettled-promise deadlock detection**:
     - After draining microtasks (`!JS_IsJobPending(rt)`), inspect `JS_PromiseState(ctx, root_promise)`:
       - `JS_PROMISE_FULFILLED` / `JS_PROMISE_REJECTED`: extract result or error via `JS_PromiseResult(ctx, root_promise)` and finish.
       - `JS_PROMISE_PENDING` while `pending_calls.empty()`: because the sandbox has no timers or external I/O, nothing can ever settle the promise (e.g., `await new Promise(() => {})`). Immediately fail as `Stalled` (mirroring `pi` `prelude-source.ts:511-522`).

---

## 2. `ProcDriver`-Isolated Worker vs In-Process `OffloadPool`

### 2.1 `ProcDriver` Bidirectional Pipe Audit

Verified in `include/pike/support/ProcDriver.hpp` and `src/support/ProcDriver.cpp`:

- **Conclusion: `ProcDriver` already supports full-duplex non-blocking pipes; no low-level driver expansion is needed.**
- Code evidence:
  - `SpawnConfig::stdin_pipe = true` (`ProcDriver.hpp:92-95`, `ProcDriver.cpp:692-694, 544-555`): non-blocking host write end, blocking child read end.
  - `SpawnConfig::retain_output = false` (`ProcDriver.hpp:87-91`, `ProcDriver.cpp:1298-1305`): disables in-driver output buffering and ceilings, streaming chunks directly to `OutputCallback` for long-lived or framed coprocesses.
  - `SpawnConfig::merge_stderr = false` (`ProcDriver.hpp:96-101`): keeps framed `stdout` and diagnostic `stderr` strictly separated.
  - `WriteStdin`, `SetStdinWritableCallback`, and `CloseStdin` (`ProcDriver.hpp:181-199`, `ProcDriver.cpp:838-990`): built-in `WriteNoSigpipe` (`ProcDriver.cpp:371-392`) with automatic `EPOLLOUT` backpressure callbacks on `EAGAIN`.
  - Process-group and orphan safety: `setsid()`, `PR_SET_PDEATHSIG(SIGKILL)` (`ProcDriver.cpp:543, 580-583`), non-blocking `pidfd_open` + `ReapEntry` (`ProcDriver.cpp:121-131, 242-352`), and `Cancel()` with `SIGTERM -> SIGKILL` escalation (`ProcDriver.cpp:1008-1071`).
  - Existing production precedent: `src/tools/McpStdioClient.cpp:160-223` already runs full bidirectional NDJSON framing with outbound backpressure on `ProcDriver`.
- **Optional hardening note**: `ProcDriver::SpawnConfig` does not carry pre-`exec` `rlimit`/`PR_SET_NO_NEW_PRIVS` hooks, which is not a blocker — the worker process applies `prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)` and `setrlimit(RLIMIT_NOFILE / RLIMIT_NPROC=0 / RLIMIT_CORE=0)` itself immediately on startup before initializing QuickJS.

### 2.2 Worker Packaging and Offline Unit-Test (ADR-0011) Analysis

Verified against `src/app/main.cpp:85-162`, `CMakeLists.txt:103-164`, `tests/test_main.cpp:1-2`, and `scripts/check.sh:93, 177-185`:

| Option | Production Deployment | Offline Testing (`pike_tests`, ADR-0011) | Trade-offs |
| :--- | :--- | :--- | :--- |
| **Option A: `ProcDriver` + Self-Exec** (`/proc/self/exe --internal-codemode-worker`) | Preserves **single native binary `pike`** (ADR-0007); `src/app/main.cpp` intercepts the hidden flag before `ParsePikeCli` | **Trap**: `tests/test_main.cpp:1-2` uses `DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`, so `/proc/self/exe` inside `pike_tests` is `pike_tests`. **Fix**: replace with a ~10-line custom `main()` dispatching `--internal-codemode-worker` to a public `pike_tools` entry point before running `doctest::Context`. Keeps `--target pike_tests` decoupled from building `pike` (`CMakeLists.txt:162-164`). | Pros: single binary, zero path-lookup drift, real process isolation in unit tests. Cons: exec maps the full binary (though Linux demand paging keeps cold RSS/latency minimal at ~1–3 ms). |
| **Option B: `ProcDriver` + Separate Helper Binary** (`pike_codemode_worker`) | Installed alongside `pike` and resolved relative to `/proc/self/exe`; tests receive `PIKE_CODEMODE_WORKER_BIN` (analogous to `PIKE_FAKE_MCP_SERVER_BIN`, `CMakeLists.txt:116-120, 159-160`) | Must be added to `ALL_RUNTIME_TARGETS` (`scripts/check.sh:93`); `--target pike_tests` alone does not rebuild it | Pros: minimal worker linkage (`qjs` + `glaze` only), smallest attack surface. Cons: breaks single-binary distribution and introduces runtime path/version skew risks. |
| **Option C: In-Process `OffloadPool` Stepped VM** | No subprocess; `qjs` linked into `pike_tools` | Pure in-process tests compatible with `OffloadPool::CreateInline` | **Fatal drawbacks**: see Section 2.4 — cannot `SIGKILL` stuck C builtins (e.g., catastrophic RegExp backtracking) and shares host address space with decrypted credentials. |

> **Key insight**: Option A (Self-Exec + ~10-line custom `tests/test_main.cpp`) simultaneously preserves **ADR-0007 single-binary hosting**, **ADR-0011 zero-external-daemon fast unit tests**, and **OS process-group isolation with `SIGKILL`**. Exposing one narrow public entry function in `include/pike/tools/` lets both `src/app/main.cpp` and `tests/test_main.cpp` invoke it with zero private test includes.

### 2.3 `ToolPipeline` Nested / Re-Entrant Execution Audit

Verified across `include/pike/tools/ToolPipeline.hpp`, `src/tools/ToolPipelineImpl.hpp`, `src/tools/ToolPipeline.cpp`, `src/session/SessionCoordinator.cpp`, `src/session/ReadModel.cpp`, and `src/cli/JsonEventStream.cpp`:

1. **Multi-batch data structure (already present)**:
   - `ToolPipeline::Impl::active_batches` is a `std::vector<std::shared_ptr<ActiveBatch>>` (`ToolPipelineImpl.hpp:121`), with `ActiveBatchGuard` (`ToolPipeline.cpp:1144-1167`) erasing each batch cleanly on coroutine exit. Structurally, `ToolPipeline` already supports concurrent batches.

2. **Gap 1 — Top-level observer, `ReadModel`, and `JsonEventStream` pollution (high risk)**:
   - `ToolPipeline::Impl::ExecuteSingleCall` (`ToolPipeline.cpp:957-979`) unconditionally invokes `impl->Notify(req, kStarted / kFinished)`.
   - `SessionCoordinator::Impl::AttachPipelineObservers` (`src/session/SessionCoordinator.cpp:338-368`) maps `ExecutionObserver` directly into `Publish(ToolStarted)` and `Publish(ToolPhaseChanged{running=false})`.
   - However, `ReadModelBase::active_tools` (`src/session/ReadModel.cpp:286-297`) only removes entries on `ToolCompleted` (emitted solely by top-level `PromptRun::ExecuteAndCommitToolBatch`), and `JsonEventStream.cpp:571-579` increments `state_->active_tools_in_flight` and emits top-level `tool_execution_start` on every `ToolStarted`.
   - **Impact**: Re-entering `ExecuteBatch` directly injects permanent orphan tool rows into `ReadModelBase::active_tools` (until `RunFinished`) and emits unclosed top-level `tool_execution_start` frames on `--mode json`/`--mode rpc`. Likewise, `SetOutputObserver` (`ToolPipeline.cpp:1196-1198`) would leak nested `bash` `ToolOutputDelta` chunks under unowned IDs.
   - **Required fix**: Add an internal nested dispatch entry point in `ToolPipeline::Impl` that **bypasses top-level `ExecutionObserver` and `OutputObserver`**, reporting structured progress through a dedicated `ProgressObserver` channel instead.

3. **Gap 2 — Recursion prevention and visibility checks**:
   - `ToolPipeline::Impl::Validate` (`ToolPipeline.cpp:380-408`) checks `FindBuiltin`/`FindDynamic` and `dynamic->exposure == ToolExposure::kHidden`, but **does not check `IsActiveTool()` or `ToolExposure::kModelOnly`**.
   - `ToolExposure::kModelOnly` already exists (`include/pike/tools/ToolPipeline.hpp:38`, used by `tool_search` at `src/tools/ToolWireSchemas.cpp:726`).
   - **Required fix**: Register `codemode` with `ToolExposure::kModelOnly` and enforce in nested dispatch that the target is not `kModelOnly`, `kHidden`, or excluded by `IsExcludedBySelection` (preventing both `codemode -> codemode` recursion and bypassing `--exclude-tools`/`--no-builtin-tools`/`--no-tools`). Registered `kDeferred` tools remain callable from scripts.

4. **Gap 3 — Concurrency cap and write serialization**:
   - `BuildBatchSchedule` (`ToolPipeline.cpp:981-1009`) groups contiguous `read_only` tools into `WhenAll` waves and serializes write/shell tools only **within a single top-level batch**.
   - When a script runs `Promise.allSettled([tools.read(...), tools.edit(...), tools.bash(...)])`, calls arrive individually from the worker. Without host guards, a script could spawn hundreds of simultaneous calls (exhausting FDs or saturating `OffloadPool`) or run concurrent `edit`/`write` mutations on the same file.
   - **Required fix**: Enforce per-script concurrency and total call budgets (e.g., `max_concurrent_nested_calls = 8`, `max_tool_calls = 200`), running `read_only` nested calls concurrently while serializing non-`read_only` nested calls on the host.

5. **Gap 4 — `CancelToken` propagation (well-supported; must be linked)**:
   - `ExecuteBatch` chains `external_token.OnCancel` to `active->cancel` (`ToolPipeline.cpp:1170-1177`), with `AwaitAsyncTool` applying `kGracefulSettle` (500 ms partial-output settle, ADR-0010) for `bash` and `kImmediate` for `grep`/`find`/dynamic tools (`ToolPipeline.cpp:600-739, 917`).
   - `codemode` should own a script-local `pike::CancelSource nested_cancel` chained to the outer call's `CancelToken`, firing `nested_cancel.Cancel()` on any terminal event (operator `Interrupt`, timeout, `exit()`, `return`, or uncaught error).

6. **Gap 5 — `ToolOutcome::structured_json` semantic mismatch (critical finding)**:
   - In Pike, `ToolOutcome::structured_json` (`include/pike/tools/ToolPipeline.hpp:144`) carries two distinct meanings:
     - **MCP dynamic tools** (`src/tools/McpToolSource.cpp:96-98, 452`): `DynamicTool::output_schema_json` holds MCP `outputSchema`, and `ToolOutcome::structured_json` holds MCP `structuredContent` (complete programmatic return value).
     - **Built-in `bash`/`read`/`edit`** (`src/tools/BashRender.cpp:79-95, 289`, `src/tools/ReadRender.cpp:40-80`, `src/session/PromptRun.cpp:1391`): per ADR-0010, `structured_json` holds **body-free UI `details_json`** (`BashDetailsWire` has `execution_stop`, `exit_code`, `wall_time_ms`, `spill_path`, with zero stdout/stderr text).
   - **Impact**: Naively forwarding `outcome.structured_json` to JS would cause `await tools.bash({ command: "ls" })` to return **no command output at all**. The host bridge must separate UI `details_json` from programmatic script return values (Section 3.1).

### 2.4 `ProcDriver`-Isolated Worker vs In-Process `OffloadPool` Matrix

| Dimension | `ProcDriver`-Isolated Worker (Recommended, Self-Exec) | In-Process `OffloadPool` (Stepped State Machine) |
| :--- | :--- | :--- |
| **Reactor non-blocking guarantee** | **Fully non-blocking**. JS executes in a separate OS process; host uses pure `EventLoop` + `ProcDriver` async pipes (ADR-0001). | Blocking waits **deadlock** the 2-thread pool shared with `read`/`edit`/`write` and break `CreateInline`; requires complex chunked `Step()` re-entry. |
| **Hard-killing stuck JS builtins** | **Deterministic `SIGKILL` of process group**. Even if JS stalls inside a C builtin that never polls `JSInterruptHandler` (catastrophic RegExp backtracking, huge `String.repeat`/`JSON.stringify`), `ProcDriver::Cancel` kills the process group in milliseconds. | **Cannot safely terminate**. `JS_SetInterruptHandler` only polls at bytecode checkpoints; stuck C builtins leak threads indefinitely (`pthread_cancel` is unsafe and banned). |
| **OS-level sandboxing** | **Strong**. Worker self-applies `PR_SET_NO_NEW_PRIVS` and `setrlimit(RLIMIT_NOFILE / RLIMIT_NPROC=0 / RLIMIT_CORE=0)` (with optional `seccomp-bpf` later), isolating decrypted credentials in `Provider Credential Store` and host FDs from QuickJS memory bugs. | **None**. Shares address space with decrypted API keys and `Session Store` descriptors. |
| **IPC serialization cost** | `glaze`-serialized JSON frames over Linux anonymous pipes (>1 GiB/s throughput; <0.1 ms round-trip for 10 KiB payloads, negligible vs tool I/O and inference). | Still pays `JS_ParseJSON`/`JS_JSONStringify` conversion across C++/QuickJS; saves only microseconds of pipe copy. |
| **Startup latency & memory hygiene** | ~1–5 ms `fork` + `exec` + VM init; exiting after each script reclaims 100% of memory with zero cross-script fragmentation. | ~0.2–0.5 ms VM creation, but libc allocator fragmentation accumulates inside the host process. |
| **Offline tests & build complexity** | Self-Exec + 10-line `tests/test_main.cpp` dispatch: zero extra binaries, decoupled `pike_tests` build, ASan/UBSan covers both parent and child. | Simplest build; compatible with zero-thread `CreateInline` tests. |

**Verdict**: For Linux-native Pike with a mature `ProcDriver`, **`ProcDriver`-isolated self-exec workers win across security, deterministic hard-kill, `OffloadPool` decoupling, and simplicity**.

### 2.5 Explicit ADR-0007 Boundary Conflict

> _Contradicts ADR-0007 (native runtime boundaries), but worth reopening because…_

Verbatim text in `docs/adr/0007-native-runtime-boundaries-and-multi-session-hosting.md:13, 18`:
- Line 13: *"Extensibility uses MCP (`stdio` and Streamable HTTP), Skills, Prompt Templates, Themes, and machine JSON/RPC protocols rather than an in-process scripting VM."*
- Line 18: *"**Embedded scripting runtime (e.g. JS/Lua VM) for extensions.** Rejected: expands attack surface, binary complexity, and state coupling across the single-threaded reactor when MCP and declarative resources already cover extensibility cleanly."*

**Boundary analysis**:
1. ADR-0007 rejected an **in-process scripting runtime for user extensions/plugins** (third-party JS/Lua hooking into the reactor, holding persistent session state, or driving UI/protocol lifecycles). That decision remains sound and unchanged.
2. Codemode is fundamentally different: it is a **model-facing, stateless, single-call, process-isolated tool-orchestration sandbox** — loading no user extension scripts, exposing no Pike internals or session state, running outside the host address space via `ProcDriver`, and funneling all external effects through `ToolPipeline`.
3. **Governance action**: Per `docs/agents/domain.md:32-36`, record this boundary via a dedicated ADR (ADR-0012) and clarify ADR-0007 to explicitly distinguish forbidden in-process extension VMs from process-isolated `Script Execution`.

---

## 3. Primary-Source Comparison of `pi` and `opencode` Codemode (v1-Relevant)

Sources examined directly:
- `pi`: `/home/lansy/Work/github/coding-agent/pi/packages/codemode/src/` (`identifier.ts`, `source.ts`, `types.ts`, `declarations.ts`, `runtime/protocol.ts`, `runtime/vm.ts`, `runtime/execution.ts`, `runtime/prelude-source.ts`, `runtime/host.ts`, `runtime/inline.ts`), `pi/packages/coding-agent/src/extensions/codemode/` (`tool.ts`, `execute.ts`, `renderer.ts`), and `core/tools/` (`bash.ts`, `read.ts`).
- `opencode`: `/home/lansy/Work/github/coding-agent/opencode/packages/codemode/src/codemode/` (`codemode.ts`, `tool-runtime.ts`, `tool-schema.ts`, `scan.ts`) and `opencode/packages/core/src/codemode/` (`tool.ts`, `catalog.ts`, `instructions.ts`, `job.ts`).

### 3.1 Tool Naming, Dispatch, and Return/Error Semantics

| Dimension | `pi` Implementation | `opencode` Implementation | Pike v1 Takeaway |
| :--- | :--- | :--- | :--- |
| **Namespace & access** | Flat `tools.<jsName>` + raw alias `tools["<raw>"]` (`prelude-source.ts:215-227`). `toCodemodeIdentifier` replaces non-identifier chars with `_` (`identifier.ts:5-12`); first-come on collisions. `Proxy` on `tools` throws immediate `TypeError` with near-match suggestions (`prelude-source.ts:231-255`). | Hierarchical trie `tools.ns.name` preserving bracket notation `tools.ns["tool-name"]` (`tool-runtime.ts:114-148`, `core/tool.ts:152`), paired with AST static scanning (`scan.ts:16-22, 226-267`) forbidding dynamic `tools[expr]` or aliasing for upfront permission checks. | Pike tool names are already flat (`read`, `edit`, `bash`, `mcp__<srv>__<tool>`). Flat `tools.<jsName>` + `tools["<raw>"]` + `Proxy` typo hints fit naturally with zero AST parser overhead. |
| **Return values & structured outputs** | Tools declaring `outputSchema` with `structuredContent` resolve to `structuredContent` **regardless of `isError`** (`execute.ts:508-520`). Notably: `bash` (`core/tools/bash.ts:56-60, 441-462`) resolves on non-zero exit codes to `{ output, truncated, full_output_path?, exit_code, wall_time_seconds }` with a 1 MiB output cap; `read` (`core/tools/read.ts:33-38, 355`) resolves to `string` or an image block. Other tools resolve to text and reject `Error` on failure. | Prefers `executed.output`, falling back to joined text or `null` (`core/tool.ts:503-509`); automatically collects nested file/image attachments (`core/tool.ts:270-273, 656-669`); errors reject as `ToolFailure`. | **Avoid the Pike `structured_json` trap** (Section 2.3): (1) MCP tools with `output_schema_json` pass through `structured_json` regardless of `is_error`; (2) nested `bash` resolves to `{ output, exit_code, execution_stop, truncated, spill_path?, wall_time_ms }` (1 MiB budget, non-zero `Exited`/`OrphanedPipe` resolves, `TimedOut`/`Aborted`/`SpawnFailed` rejects, `background_tasks_enabled = false`); (3) other tools resolve to text `content` and reject `Error` on failure. |
| **Anti-recursion** | `codemode` uses `exposure: "model-only"` and `getCodemodeCallableTools` filters out `CODEMODE_TOOL_NAME` (`tool.ts:164-166, 433`). | `execute` is omitted from `inventory.tools`. | Reuse Pike's `ToolExposure::kModelOnly` (`ToolPipeline.hpp:38`) and unconditionally block all `kModelOnly`, `kHidden`, and excluded tools in nested dispatch. |

### 3.2 Script Input Contract and Output Projection (Budgets & Spill)

| Dimension | `pi` Implementation | `opencode` Implementation | Pike v1 Takeaway |
| :--- | :--- | :--- | :--- |
| **Input format** | JSON `{ code: string }` plus optional OpenAI Lark grammar (`source.ts:22-30`, `tool.ts:437`); optional first-line `// @options: {...}` replaced by an empty line to preserve line numbers (`source.ts:39-125`). | `{ code: string }` (plus `timeout`/`background` under `full_codemode`), `freeform: { type: "text", field: "code" }`, and heredoc `// @input: name <<'END'` (`core/tool.ts:159-164, 195-200`). | Pike's `pike::ai::ToolSchema` (`include/pike/ai/InferenceRequest.hpp:72-77`) is standard JSON Schema only. **v1 uses one `snake_case` `Wire Struct`** (`{ code, timeout_ms?, max_output_tokens? }`, ADR-0005), requiring zero `ProviderAdapter` changes and avoiding dual option channels. |
| **Output channels** | `text(val)`, `image(...)` (base64 + magic-byte check + temp file save, `prelude-source.ts:378-431`, `execute.ts:448-476`), `console.*` (collected into `<console_output>`), top-level `return`, `exit()`. Multiple text items get `==> text N/M <==` headers (`execute.ts:356-375`). | Prefers explicit `return`, falls back to final top-level expression value (`core/tool.ts:153`); `Logs:` + `Warnings:` blocks; auto-collected files. | `text()` + `console.*` + top-level `return` + `exit()` works natively in QuickJS `(async () => { ... })` with zero AST rewriting (unlike final-expression capture in `psychoscript`). Defer `image()` to v1.5. |
| **Budgets & Spill** | Two layers: VM hard cap (`16 MiB` chars / `100,000` items, `prelude-source.ts:42-43, 344-357`) and host budget (`10,000` est. tokens = 40 KB) keeping 50% head + 50% tail with full output written to a temp file (`execute.ts:340-342, 483-506`). | `ExecutionLimits.maxOutputBytes` + `ToolOutput.truncate` with full output saved to disk (`core/job.ts:45-48, 82`). | Align with Pike primitives: (1) worker hard cap (`16 MiB` / `100,000` items); (2) host `Read Budget` (`50,000` chars / `12,500` est. tokens / `2,000` lines, overridable by `max_output_tokens`) with head+tail elision and session-scoped **`Output Spill`** (`src/tools/OutputSpillover.hpp`, ADR-0010) for `read(path, offset, limit)` continuation. |

### 3.3 Tool Declaration Rendering and Prompt Cache Stability

Preserving KV-cache prefix stability while MCP servers connect or `tool_search` activates tools is critical:

1. **`pi` approach (exposure-partitioned frozen description + budgeted TS declarations)**:
   - `declarations.ts` renders JSON Schema into compact TypeScript types (`MAX_REF_EXPANSIONS = 32` at `12, 160-199`; `DEFAULT_INPUT_SCHEMA_MAX_CHARS = 16_000` at `10`), dropping constraint tags first and falling back to `unknown` on overflow (`139-145`).
   - `prepareCodemodeLoadout` (`tool.ts:370-406`) supports `mode: "on"` (direct tools remain declared; `codemode` omits direct and deferred tools) and `mode: "only"` (direct tools hidden and listed inside `codemode` under `inlineBudget`).
   - **Cache-stability invariant** (`tool.ts:229-232, 367-368`): `codemode`'s description never includes `deferred` tools, keeping it byte-identical as deferred tools activate; scripts discover unlisted tools via `ALL_TOOLS`, `searchTools()`, `describeTool()`, and `describeNamespace()`.
2. **`opencode` approach (100% static description + append-only catalog deltas)**:
   - `execute`'s tool description is completely static (`core/tool.ts:139-167`), while tool catalogs live in `Instructions` (`catalog.ts:52-131`, `INLINE_BUDGET = 2_000` tokens).
   - Mid-session catalog changes never mutate earlier context; `CodeModeInstructions.update()` (`instructions.ts:40-123`, `UPDATE_BUDGET = 1_000` tokens) appends incremental added/changed/removed reminders; scripts search unlisted tools via BM25 `search(...)` (`tool-runtime.ts:208-488`).
3. **Direct mapping onto Pike**:
   - Pike already has **`Session Genesis`** (`SessionGenesisRecord::frozen_tools`, `include/pike/session/ConversationRecord.hpp:36-42`, `src/session/ContextCompiler.cpp:366-422`), **`Runtime Context Delta`** (`ContextCompiler.cpp:204-208, 415-421`), **`ToolExposure::kDeferred`**, and BM25 **`ToolSearchRanker`** (`src/tools/ToolSearchRanker.cpp`).
   - **Pike v1 design**: Coexistence mode (`mode: "on"`), `codemode` description frozen in `Session Genesis` with zero `kDeferred` tools inlined, in-sandbox `ALL_TOOLS` / `searchTools()` / `describeTool()` / `describeNamespace()` allowing direct invocation of registered `kDeferred` tools, and mid-session catalog updates emitted solely via `Runtime Context Delta`.

### 3.4 In-Flight Cancellation, Timeouts, and Partial Output

| Scenario | `pi` Behavior | `opencode` Behavior | Pike v1 Mapping (ADR-0003 `Aborted` + ADR-0010) |
| :--- | :--- | :--- | :--- |
| **Operator `Interrupt`** | First finisher wins (`execution.ts:410-448`): aborts all pending nested calls, marks them `"cancelled"`, signals interrupt + `worker.terminate()`, returns `kind: "aborted"` preserving partial `output` and `calls` (`execute.ts:408-424, 654-669`). | Effect fiber interruption cascades to all in-flight nested calls and flushes final throttled progress (`core/tool.ts:279-281`). | `PromptRun` `run_cancel` cancels local `nested_cancel` (nested `bash` settles within 500 ms per ADR-0010; others cancel immediately) + `ProcDriver::Cancel` kills worker -> returns `ToolOutcome` (`success = false`, `error.code = kCancelled`, `ToolErrorPresentation::kToolRenderedBody`) retaining partial output, executed-call summary (`side effects are not undone`), and `spill_path`; `PromptRun` settles as `RunOutcome::kAborted`. |
| **`timeout_ms` deadline** | Total wall-clock deadline including nested calls; cancels pending calls, kills worker, keeps partial output. | `ExecutionLimits.timeoutMs`; under `full_codemode`, 2-minute timeout detaches into `CodeModeJob`. | Hard wall-clock deadline (default `120s`, clamped max `600s`) cancelling `nested_cancel` + worker, returning `Script Stop::TimedOut` with partial output and call summary (no auto-backgrounding of scripts in v1). |
| **Early exit (`exit()`/`return`) or uncaught error with unawaited calls** | `finish()` aborts lingering calls as `"cancelled"` (`execution.ts:421-426`); errors retain partial output and stack trace. | Scope close interrupts unawaited calls; reports failing call alongside completed count (`core/tool.ts:637-648`). | Any script termination triggers `nested_cancel.Cancel()` so no orphaned subprocesses survive; errors retain filtered stack traces, partial output, and executed-call summary. |

### 3.5 Observability, UI, and Protocol Projection

- **`pi`**: `CodemodeNestedCall { id, name, args (200 chars), status: running|ok|error|cancelled, durationMs?, error? (500 chars) }` pushed via `onUpdate`; `renderer.ts:18-21, 106-165` renders a single collapsible card (first 10 code lines, last 8 nested calls, first 5 output lines, `Full output:` path).
- **`opencode`**: `ExecuteCall { tool, status, input? }` with per-field/total truncation (`core/tool.ts:596-613`), pushed at 100 ms leading+trailing throttle (`core/tool.ts:214-238`), suppressing inner tool progress overwrites (`core/tool.ts:260-261`).
- **Minimal Pike increment**:
  1. **`ToolPipeline`** (`include/pike/tools/ToolPipeline.hpp`): keep top-level `ExecutionObserver`/`OutputObserver` isolated from nested calls; add `ProgressObserver` emitting ~100 ms throttled (and immediately flushed on completion) body-free `CodemodeProgressWire`.
  2. **`Read Model`** (`include/pike/session/ReadModel.hpp`): add `ActiveToolExecution::progress_json` and `ReadModelPatchPayload::ToolProgressUpdated { tool_call_id, progress_json }`, preserving `Apply(Base, Patches...) == Snapshot()` (ADR-0002). Persist body-free `CodemodeDetailsWire` (`script_stop`, `wall_time_ms`, call summary, truncation/budget metadata, `spill_path`) in `ToolExecutionRecord::details_json`.
  3. **CLI wire streams (`--mode json` / `--mode rpc`)**: `src/cli/JsonEventStream.cpp:580-595` already reserves `"details"` inside `tool_execution_update.partialResult` (currently `{}`); filling `progress_json` there provides a zero-breaking-change extension.
  4. **TUI (`pike_tui`)**: add collapsible `RenderCodemodeCard` (parallel to `RenderBashCard`) driven solely by `ActiveToolExecution::progress_json` and `ToolExecutionRecord::details_json`, keeping `Headless Core` free of terminal escapes.

---

## 4. Pike v1 Minimal Scope vs v2+ Deferred Scope

| Capability | Pike **v1 (Minimal Tool Orchestration)** | **v2+ Deferred** | Rationale |
| :--- | :--- | :--- | :--- |
| **Engine & isolation** | QuickJS-ng (`v0.18.0` static lib) + `ProcDriver` Self-Exec worker; zero FS/net/timers/modules; `JS_SetMemoryLimit` + `JS_SetMaxStackSize` + `JS_SetInterruptHandler` + `PR_SET_NO_NEW_PRIVS` + `setrlimit` | Fine-grained `seccomp-bpf` allowlist, warm pre-forked worker pool | v1 already achieves OS memory isolation and deterministic `SIGKILL`; `seccomp` and pooling layer on cleanly later. |
| **Callable surface** | Flat `tools.<jsName>` + `tools["<raw>"]` + `Proxy` typo hints across built-in and MCP tools; `kModelOnly` anti-recursion; nested `bash` structured return (1 MiB, non-zero resolve, no backgrounding) + MCP `output_schema_json` passthrough | `full_codemode` virtual FS (`Bun.file`/`fs`), `fetch` HTTP, sub-agent `agent()`/`llm()` | v1 focuses strictly on pure tool orchestration with zero new direct FS/network surface. |
| **Input contract** | Standard JSON `Wire Struct`: `{ code, timeout_ms?, max_output_tokens? }`; line-1 `(async () => { ... })` wrapper | `pike_ai` freeform/Lark grammar, `// @options:` header, `// @input:` heredoc | Zero `ProviderAdapter` changes; 100% compatible with every model/provider. |
| **Output & spill** | `text()`, `console.*`, top-level `return`, `exit()`; worker cap (`16 MiB` / `100k` items) + host `Read Budget` + session `Output Spill` | `image()` inline multimodal output and temp image spill | Pure text/JSON covers core engineering workflows; `image()` adds cleanly in v1.5. |
| **Discovery & cache** | Coexistence (`mode: "on"`) frozen in `Session Genesis` without `kDeferred`; in-sandbox `ALL_TOOLS` + `searchTools()` (`ToolSearchRanker`) + `describeTool()` + `describeNamespace()`; dynamic changes via `Runtime Context Delta` | `mode: "only"` hiding direct tools | Preserves existing direct-tool workflows and prompt-cache prefixes while unlocking deferred MCP tools. |
| **Cancellation & observability** | Cascading `CancelToken`, ADR-0003 `Aborted` partial output + call summary, ~100 ms throttled `ToolProgressUpdated` + `CodemodeDetailsWire` + TUI/JSON/RPC projection | Auto-backgrounding scripts into `Background Jobs`, cross-turn `store()`/`load()` JSONL entries, `models.*` classifiers/image gen, deterministic replay journals | Advanced persistence/replay primitives significantly expand v1 complexity and belong in later phases. |

---

## 5. Design Decisions Carried Into `/grill-with-docs` (Resolved in ADR-0012)

1. **Worker packaging**: `ProcDriver` Self-Exec (`/proc/self/exe --internal-codemode-worker` + custom `tests/test_main.cpp`) vs separate `pike_codemode_worker` binary -> **Settled: Self-Exec**.
2. **Default enablement & naming**: Default-on coexistence (`mode: "on"`) with flat `tools.<jsName>` vs opt-in or `mode: "only"` -> **Settled: default-on coexistence, flat `tools.<jsName>` + `tools["<raw>"]`**.
3. **Nested `bash` contract**: Structured `{ output, exit_code, execution_stop, truncated, spill_path?, wall_time_ms }` (1 MiB budget, non-zero resolve, `background_tasks_enabled = false`) -> **Settled**.
4. **Concurrency & write safety**: Bounded concurrency (`8`), total call cap (`200`), concurrent `read_only` + serialized non-`read_only` -> **Settled**.
5. **`image()` in v1**: Deferred to v1.5 -> **Settled**.
6. **Input contract**: Standard `snake_case` `Wire Struct` only (`{ code, timeout_ms?, max_output_tokens? }`), no `// @options:` -> **Settled**.
7. **Governance & rules**: New ADR-0012, clarified ADR-0007, updated `GLOSSARY.md` (`Script Execution`, `Script Stop`, `Output Spill`, `Tool Exposure`), and `codemode`/`quickjs` lifted from `legacy_debt_tokens` -> **Settled**.
8. **Preset validation**: Verify QuickJS-ng under all 4 `CMakePresets.json` presets (`dev`, `gcc`, `sanitize` ASan+UBSan, `release` Clang Full LTO + `-Oz`) during implementation -> **Tracked in Spec/Ticket acceptance criteria**.

---

## Primary-Source Index

- **QuickJS-ng upstream**:
  - Repository & license: [`https://github.com/quickjs-ng/quickjs`](https://github.com/quickjs-ng/quickjs)
  - Releases (including `v0.18.0`): [`https://github.com/quickjs-ng/quickjs/releases`](https://github.com/quickjs-ng/quickjs/releases)
  - Build & C API: `CMakeLists.txt`, `quickjs.h`, `quickjs.c`, `api-test.c` (upstream `quickjs-ng/quickjs`)
- **Pike source and docs** (`/home/lansy/Work/github/coding-agent/pike/`):
  - Build & rules: `CMakeLists.txt:1-164`, `cmake/Dependencies.cmake:1-317`, `cmake/CompilerOptions.cmake:1-131`, `cmake/ArchitectureBoundary.cmake:1-215`, `CMakePresets.json:1-54`, `scripts/check_architecture_rules.py:1-1059`, `scripts/check.sh:1-200`, `tests/test_main.cpp:1-2`, `src/app/main.cpp:85-162`
  - Reactor & drivers: `include/pike/support/EventLoop.hpp:1-173`, `include/pike/support/ProcDriver.hpp:1-234`, `src/support/ProcDriver.cpp:1-1474`, `include/pike/support/OffloadPool.hpp:1-225`, `src/support/OffloadPool.cpp:1-276`
  - Tool pipeline & kernels: `include/pike/tools/ToolPipeline.hpp:1-287`, `src/tools/ToolPipelineImpl.hpp:1-125`, `src/tools/ToolPipeline.cpp:1-1557`, `src/tools/McpStdioClient.cpp:1-250`, `src/tools/OutputSpillover.hpp:1-18`, `src/tools/ToolWireSchemas.hpp:1-116`, `src/tools/ToolWireSchemas.cpp:700-755`, `src/tools/BashKernelTypes.hpp:1-146`, `include/pike/tools/BashDetailsWire.hpp:1-55`, `src/tools/BashRender.cpp:1-100`, `src/tools/BashExecutor.cpp:420-520`, `src/tools/ReadKernel.hpp:1-120`, `src/tools/ReadRender.cpp:1-80`
  - Session, context & protocol: `include/pike/ai/InferenceRequest.hpp:1-96`, `include/pike/session/ConversationRecord.hpp:1-220`, `include/pike/session/ReadModel.hpp:1-607`, `src/session/ReadModel.cpp:100-330`, `src/session/ContextCompiler.cpp:1-643`, `src/session/PromptRun.cpp:1-450, 850-1658`, `src/session/SessionCoordinator.cpp:330-395`, `include/pike/cli/RpcMode.hpp:1-58`, `src/cli/JsonEventStream.hpp:1-62`, `src/cli/JsonEventStream.cpp:560-625`
  - Domain docs & ADRs: `GLOSSARY.md`, `docs/agents/domain.md`, `docs/adr/0001-*.md`, `0002-*.md`, `0003-*.md`, `0007-*.md`, `0010-*.md`, `0011-*.md`, `0012-*.md`
- **`pi` source** (`/home/lansy/Work/github/coding-agent/pi/`):
  - `packages/codemode/src/`: `identifier.ts:1-12`, `source.ts:1-125`, `types.ts:1-254`, `declarations.ts:1-351`
  - `packages/codemode/src/runtime/`: `protocol.ts:1-93`, `vm.ts:1-341`, `execution.ts:1-573`, `prelude-source.ts:1-524`, `host.ts:1-88`, `inline.ts:1-126`
  - `packages/coding-agent/src/extensions/codemode/`: `tool.ts:1-461`, `execute.ts:1-800`, `renderer.ts:1-166`
  - `packages/coding-agent/src/core/tools/`: `bash.ts:1-60, 290-470`, `read.ts:1-65, 225-260`
- **`opencode` source** (`/home/lansy/Work/github/coding-agent/opencode/`):
  - `packages/codemode/src/codemode/`: `codemode.ts:1-387`, `tool-runtime.ts:1-800`, `tool-schema.ts:1-335`, `scan.ts:1-393`
  - `packages/core/src/codemode/`: `tool.ts:1-669`, `catalog.ts:1-184`, `instructions.ts:1-165`, `job.ts:1-144`
