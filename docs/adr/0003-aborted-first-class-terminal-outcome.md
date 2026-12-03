# Aborted as a First-Class Terminal Outcome

Status: accepted

## Context

Encoding an operator interrupt solely as an error conflates intentional user control with system or provider failure, causing misleading error diagnostics, unwanted automatic retries, or lost details when a real provider error races with an interrupt.

## Decision

- **Three contract-layer terminal outcomes:** A Prompt Run ends as `completed`, `aborted`, or `error` (`pike::session::RunOutcome`). Layer-0 `pike::Result<T>` remains two-channel with `ErrorCode::kCancelled` reserved; an internal `pike_session` helper (`ClassifyRunOutcome`) derives the outcome at the session boundary, observed through `Session Coordinator` and `Read Model`.
- **Cancellation outranks in-flight errors:** When an interrupt was requested during a run, even a concurrent provider failure resolves to `aborted` with the error preserved as outcome detail.
- **Total `stop_reason` mapping:** Assistant turn records derive `stop_reason` via the internal, switch-exhaustive `FormatStopReason` helper in `src/session/RunOutcome.cpp`, where `aborted` and `error` outcomes outrank model `finish_reason`, observed through `Session Coordinator` and `Read Model`.
- **Non-transient recovery & distinct presentation:** `RecoveryPolicy` treats `kCancelled` as non-transient (never retried or compacted), interrupted tools commit `"Operation aborted"` results preserving partial output, TUI renders abort details without an `"Error:"` prefix, and headless print mode (`-p` / `--mode text|json`) exits non-zero with the abort detail on `stderr`.

## Considered Options

- **Three-channel layer-0 `Result<T>`.** Rejected: forces every low-level caller to handle three channels for a distinction that only exists at the Prompt Run contract boundary.
- **Error-outranks-cancellation priority.** Rejected: motivated by cross-thread races that do not exist on Pike's single-threaded reactor.
