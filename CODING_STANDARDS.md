# Coding Standards (Judgement Calls)

Consumed during PR and diff review (`/code-review`). Mechanical rules are enforced by `scripts/check_architecture_rules.py`, `scripts/check_tidy.py`, and `scripts/check_test_tus.py`; skip anything those scripts catch and check every judgement call below against the diff.

## 1. RAII Member Destruction Order
- **Handles last**: When a type owns a C handle or callback registration (`UniqueCurlEasy`, `UniqueCurlMulti`, subscriptions, timers) alongside state referenced by its cleanup callbacks (`handlers`, `request_headers`, `request_body`, maps), declare the handle **last** so reverse member destruction tears it down before any referenced state.
- **Null-tolerant `.reset()` deleters**: When calling `.reset()` on a `std::unique_ptr` whose deleter invokes callbacks back into the owner, ensure those callbacks tolerate the pointer already being `nullptr` (`unique_ptr::reset()` clears the pointer before running the deleter).

## 2. Re-Entrancy Across Synchronous Callbacks
- **Release owners after the frame unwinds**: An object that observers can destroy from a synchronous callback frees its memory through `EventLoop::ReleaseAfterFrames` (see `~SessionCoordinator`), and its public entry points open an `EventLoop::CallFrame`, so frames still running inside it never touch freed memory. Tear down anything that reaches into sibling objects (pipeline, pools, runtimes) before parking the release. The rules below still apply until a module has migrated.
- **Snapshot before invoke**: Copy or move every member or injected `std::function` / `std::move_only_function` (observers, clocks, timer/cancel hooks) into a local before calling it, so re-entrant destruction of `*this` or container erasure cannot destroy the active callable mid-call. For map/vector callables (e.g., `children_[op].on_output`), re-check `weak.Alive()` and re-lookup the entry before moving the callable back.
- **Re-check `weak.Alive()` after every sync boundary**: Treat any synchronous external callback, subscriber broadcast, or helper wrapping one (e.g., `CurrentTime()`, `CancelPendingTimer()`) as potentially destroying `*this`; read needed fields beforehand, hold return values in locals, and re-check `weak.Alive()` / `weak.Get()` before touching `this` again.
- **Snapshot broadcast targets**: In subscriber broadcast loops and multi-line emitters (`JsonEventEmitter`, `BroadcastCatalogUpdated`), copy the subscriber list or lines into a local vector first and re-check `weak.Alive()` before each dispatch.
- **Hold a draining guard across batch emits**: When draining pending waiters or queued events by moving them into a local vector before emitting (e.g., `write_line` or completion callbacks), keep an explicit in-flight/draining guard active across the entire emit loop so `IsIdle()` stays `false` until the last item finishes.
- **Reset timer flags on lifecycle invalidation**: On `Stop()` / `Start()` transitions calling `LifetimeOwner::Invalidate()` or `Reset()`, cancel or reset pending timer flags (e.g., `*_pending_`) so invalidated callbacks cannot leave state wedged.
- **Store completion result before releasing `state->op`**: In completion callbacks owning a cancellation handle, store the result and move `state->op` to a local before dropping it so releasing `op.cancel` cannot destroy the active lambda mid-call.
- **Cancel synchronously-stale task launches**: After `ActiveTaskSlot::Start`, explicitly `op.Cancel()` the returned `AsyncOp` if synchronous execution already cancelled, replaced, or destroyed the slot.

## 3. Explicit Failure & Completion on Owner Destruction
- **Surface cancellation explicitly**: In async completion callbacks where `weak.Get()` is `nullptr`, report an explicit cancellation error (`ErrorCode::kCancelled` / `McpErrorKind::kCancelled`) or follow an explicit no-callback contract rather than returning an empty success.
- **Settle local `on_complete` on mid-transition destruction**: When a synchronous intermediate observer (e.g., `on_started`) destroys the owner before `on_complete` fires, still settle the local `on_complete` explicitly so awaiting coroutines (`co_await`) complete rather than hang.

## 4. Concurrent Pending Request Slots
- **Handle overlapping requests explicitly**: Whenever async request state lives in `std::optional<PendingRequest>`, define overlap behavior explicitly—either reject the overlapping request with an error response or queue requests in a `std::vector<PendingRequest>` so every request ID receives an answer.

## 5. Public-Seam Specification Tests
- **Specify public behavior independently**: Every new or modified test should read as a standalone capability specification exercising only `include/pike/` seams (including a layer's own `internal/` test seams) against independent expected values. Flag side-channel state/file reads (e.g., inspecting internal `.jsonl` layouts instead of querying via public seams), tautological assertions against implementation constants, internal collaborator mocks, brittle non-contract prose matching, and cross-layer duplication of behavior already pinned in the owning module.
- **One behavior per `TEST_CASE`**: Name each new `TEST_CASE` after the single behavior it pins and put variations in `SUBCASE`s, so a failing name localizes the regression and a `./scripts/check.sh "<pattern>"` run stays targeted. Flag new cases whose name is a comma-separated list of unrelated behaviors.
- **Pin immediate effects in two steps**: Verify immediate/synchronous effects (e.g., uncoalesced flushes) with `PumpUntil(trigger)` followed immediately by `CHECK(effect)` rather than a combined `PumpUntil(trigger && effect)` that can pass via a delayed timer.

## 6. Public Surface, Error-Code Contracts & Dead Code
- **Justify every public symbol**: Public types, methods, accessors, and `Config` knobs under `include/pike/` need a live production caller or writer in `src/`, except explicit public test seams (external-boundary doubles like `ModelRuntime::CreateMock`/`OffloadPool::CreateInline`, and numeric/duration scaling knobs such as timeouts, caps, budgets, or spill thresholds). Flag zero-caller or test-only public getters, test-only injection hooks, and speculative tests.
- **Keep single-layer seams internal**: A header that only its own layer and tests include belongs in `include/pike/<layer>/internal/`, not the cross-layer `include/pike/<layer>/` surface. Flag new cross-layer headers with no includer outside their layer.
- **Preserve caller-visible `ErrorCode` contracts**: When consolidating duplicate helpers across modules (e.g., lockfiles or readers), verify whether callers depend on a specific `ErrorCode` (`kBusy` vs `kIoError`) and preserve or explicitly document any change.
- **Remove dead internal code**: When removing or refactoring a public knob or legacy path, verify no write-only or unreferenced internal fields, functions, constants, or policy structs remain under `src/`.
