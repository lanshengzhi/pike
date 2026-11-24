# Cancellation as a First-Class Terminal Outcome

Status: accepted (on-disk JSONL v3 encoding governed by [ADR-0009](./0009-pi-jsonl-v3-session-format.md); TUI abort presentation governed by [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md))

## Context

`pi` models an interrupted run as a distinct terminal outcome (`aborted`, a peer of `error`), whereas Pike initially encoded interrupts as failed runs with a magic `Cancelled` error code, risking dropped in-flight errors and misleading error presentation.

## Decision

- **Three terminal outcomes at the contract layer only:** A Prompt Run ends `completed`, `aborted`, or `error` (`pike::session::RunOutcome`). Layer-0 `pike::Result` stays two-channel with `ErrorCode::kCancelled` reserved; `ClassifyRunOutcome(terminal_error, interrupt_requested)` derives the outcome at the session boundary.
- **Cancellation outranks in-flight errors:** If an interrupt was requested during the run, even a concurrent provider error resolves to `aborted` with the real error preserved as detail (matching `pi`).
- **Dual field + total mapping:** Session state keeps both `FinishReason` and `RunOutcome`, deriving `pi`'s wire `stopReason` via the pure, switch-exhaustive `PiStopReason(finish_reason, outcome)` function (`aborted`/`error` outrank finish reason; `content_filter` maps to `error`; locked in `tests/session/RunOutcomeTest.cpp`).
- **In-flight tool parity & persistence:** Interrupted tool calls commit `"Operation aborted"` results (preserving partial output) through the ordinary journal-first path, and JSONL v3 persists `stopReason` / `errorMessage` on the `assistant` message entry ([ADR-0009](./0009-pi-jsonl-v3-session-format.md)).
- **Non-transient recovery:** `RecoveryPolicy` treats `kCancelled` as an explicit non-transient terminal case—never retried or compacted away.
- **Frontends:** TUI renders `"Operation aborted"` (or preserved detail) without prepending `"Error: "`; print mode exits non-zero with the outcome detail on stderr.

## Rejected alternatives

- **Error-outranks-cancellation priority (e.g. `kotatsu`):** Rejected; motivated by cross-thread races that single-threaded Pike does not have.
- **Three-channel layer-0 `Result`:** Rejected; would re-plumb every call site for a contract-layer distinction.
- **Thread-safe `cancellation_source` / token machinery:** Rejected; single-threaded reactor state makes a deterministic interrupt flag + operation cancel handles sufficient.
