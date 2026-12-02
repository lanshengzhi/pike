# Code Review Checklist (Judgement Calls)

Consult this checklist during PR or diff review. Mechanical checks (formatting, headers, raw heap/FD calls, ignored `chmod`/`fchmod`/`RegisterFd`/`fcntl(F_SETFL)`, unredacted `glz::format_error` in CLI/frontend, direct `glz::write*`/`glz::to<glz::JSON>`/`glz::generic::dump()` outside `pike_json/JsonWrite.hpp`, orphan public/private headers, `shared_ptr<bool>` alive tokens) are already enforced by `scripts/check_architecture_rules.py` and `scripts/check_tidy.py`; focus review attention on these non-mechanical hazards:

## 1. RAII Member Destruction Order
- When a struct/class owns a C handle or callback registration (`UniqueCurlEasy`, `UniqueCurlMulti`, subscriptions, timers) alongside state referenced by its cleanup callbacks (`handlers`, `request_headers`, `request_body`, maps), verify the handle is declared **last** so C++ reverse member destruction tears down the handle before any referenced state.
- When calling `.reset()` on a `std::unique_ptr` whose deleter invokes callbacks back into the owner, verify those callbacks tolerate the pointer already being `nullptr` (because `unique_ptr::reset()` clears the stored pointer before invoking the deleter).

## 2. Re-Entrancy Across Synchronous Callbacks
- Copy or move any member `std::function` callback/observer (`on_started_`, `on_completed_`, `write_line`, `on_idle`, etc.) into a local variable before invoking it, so a callback that destroys `*this` cannot destroy the active `std::function` storage mid-call.
- After unlocking `auto* self = weak.Get()`, capture any fields or return values needed after a synchronous subscriber broadcast, external callback, or observer invocation beforehand, and re-check `weak.Get()` / `weak.Alive()` before touching `self` again.
- For subscriber broadcast loops and multi-line event emitters (`JsonEventEmitter`, `BroadcastCatalogUpdated`), snapshot the subscriber list or output lines into a local vector first and check `weak.Alive()` before each dispatch.
- On lifecycle `Stop()` / `Start()` transitions that call `LifetimeOwner::Invalidate()` or `Reset()`, verify pending timer flags (e.g. `*_pending_`) are also cancelled or reset so invalidated timer callbacks cannot leave state wedged.

## 3. Explicit Failure & Completion on Owner Destruction (ADR-0005)
- In async completion callbacks where `weak.Get()` is `nullptr`, report an explicit cancellation error (`ErrorCode::kCancelled` / `McpErrorKind::kCancelled`) or follow an explicit no-callback contract — always surface failure rather than a silent empty success.
- When a synchronous intermediate observer (e.g. `on_started`) destroys the owner mid-transition while an operation's `on_complete` callback has not yet fired, still settle that local `on_complete` callback explicitly so awaiting coroutines (`co_await`) cannot hang.
- When consolidating duplicate helpers across modules (e.g. lockfiles or readers), verify whether callers depend on a specific `ErrorCode` (`kBusy` vs `kIoError`) and preserve or document any error-code change.

## 4. `PIKE_LIFETIMEBOUND` & View Accessors
- Public member methods returning `std::string_view` or `std::span` backed by `*this` carry `PIKE_LIFETIMEBOUND` (`include/pike/support/LifetimeGuard.hpp`).

## 5. Concurrent Pending Request Slots
- Whenever async request state is tracked in `std::optional<PendingRequest>`, verify what happens if a second overlapping request of the same kind arrives before the first finishes: either explicitly reject overlapping requests with an error response, or queue them (`std::vector<PendingRequest>`) so no request ID is silently overwritten and left unanswered.

## 6. Public-Seam Specification Tests (ADR-0011)
- Verify every new or modified test reads as a standalone capability specification (WHAT, not HOW) and exercises only public `include/pike/` seams.
- Reject side-channel verification (reading internal `.jsonl` layouts or private state instead of reopening/querying via public seams), tautological assertions (comparing against implementation constants), internal collaborator mocks, brittle non-contract prose matching, and cross-layer duplication of behavior already tested in the deeper owning module.

## 7. Public Config Knobs & Dead Internal Surface
- Public `Config` structs carry only knobs with live production callers or explicit ADR-0011 test-boundary scaling seams (timeouts, caps, budgets, spill thresholds); flag zero-caller speculative hooks and speculative tests.
- When removing a public knob or legacy code path, verify no unreferenced internal functions, constants, or policy structs remain in private `src/*` headers or `.cpp` files.
