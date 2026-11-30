# Code Review Checklist (Judgement Calls)

Consult this checklist during PR or diff review. Mechanical checks (formatting, headers, raw heap/FD calls, ignored `chmod`/`fchmod`/`RegisterFd`/`fcntl(F_SETFL)`, unredacted `glz::format_error` in CLI/frontend, orphan public headers, `shared_ptr<bool>` alive tokens) are already enforced by `scripts/check_architecture_rules.py` and `scripts/check_tidy.py`; focus review attention on these non-mechanical hazards:

## 1. RAII Member Destruction Order
- When a struct/class owns a C handle or callback registration (`UniqueCurlEasy`, `UniqueCurlMulti`, subscriptions, timers) alongside state referenced by its cleanup callbacks (`handlers`, `request_headers`, `request_body`, maps), verify the handle is declared **last** so C++ reverse member destruction tears down the handle before any referenced state.
- When calling `.reset()` on a `std::unique_ptr` whose deleter invokes callbacks back into the owner, verify those callbacks tolerate the pointer already being `nullptr` (because `unique_ptr::reset()` clears the stored pointer before invoking the deleter).

## 2. Re-Entrancy After `WeakHandle::Get()`
- After unlocking `auto* self = weak.Get()`, never continue dereferencing `self` across any synchronous subscriber broadcast, external callback, or observer invocation that could destroy the owner. Capture any needed fields beforehand or re-check `weak.Get()` afterward.
- When a single event emits multiple output lines (e.g. `JsonEventEmitter`), collect lines into a local vector first and check `weak.Alive()` after each emitted line rather than invoking an external write callback inline from inside the emitter.
- On lifecycle `Stop()` / `Start()` transitions that call `LifetimeOwner::Invalidate()` or `Reset()`, verify pending timer flags (e.g. `*_pending_`) are also cancelled or reset so invalidated timer callbacks cannot leave state wedged.

## 3. Explicit Failure on Owner Destruction (ADR-0005)
- In async completion callbacks where `weak.Get()` is `nullptr`, report an explicit cancellation error (`ErrorCode::kCancelled` / `McpErrorKind::kCancelled`) or follow an explicit no-callback contract — never report a silent success with an empty value.
- When consolidating duplicate helpers across modules (e.g. lockfiles or readers), verify whether callers depend on a specific `ErrorCode` (`kBusy` vs `kIoError`) and preserve or document any error-code change.

## 4. `PIKE_LIFETIMEBOUND` & View Accessors
- Public member methods returning `std::string_view` or `std::span` backed by `*this` carry `PIKE_LIFETIMEBOUND` (`include/pike/support/LifetimeGuard.hpp`).

## 5. Concurrent Pending Request Slots
- Whenever async request state is tracked in `std::optional<PendingRequest>`, verify what happens if a second overlapping request of the same kind arrives before the first finishes: either explicitly reject overlapping requests with an error response, or queue them (`std::vector<PendingRequest>`) so no request ID is silently overwritten and left unanswered.

## 6. Public-Seam Specification Tests (ADR-0011)
- Verify every new or modified test reads as a standalone capability specification (WHAT, not HOW) and exercises only public `include/pike/` seams.
- Reject side-channel verification (reading internal `.jsonl` layouts or private state instead of reopening/querying via public seams), tautological assertions (comparing against implementation constants), internal collaborator mocks, brittle non-contract prose matching, and cross-layer duplication of behavior already tested in the deeper owning module.
