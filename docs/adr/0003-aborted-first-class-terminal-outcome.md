# Aborted as a First-Class Terminal Outcome

Status: accepted

## Context

Encoding an operator interrupt solely as an error conflates intentional user control with system or provider failure, causing misleading error diagnostics, unwanted automatic retries, or lost details when a real provider error races with an interrupt.

## Decision

- **Three contract-layer terminal outcomes:** A Prompt Run ends as `completed`, `aborted`, or `error` (`pike::session::RunOutcome`). Layer-0 `pike::Result<T>` remains two-channel with `ErrorCode::kCancelled` reserved; `ClassifyRunOutcome(terminal_error, interrupt_requested)` derives the outcome at the session boundary.
- **Cancellation outranks in-flight errors:** When an interrupt was requested during a run, even a concurrent provider failure resolves to `aborted` with the error preserved as outcome detail.
- **Total `stop_reason` mapping:** Assistant turn records derive `stop_reason` via the switch-exhaustive `FormatStopReason(finish_reason, outcome)` function (`aborted` and `error` outrank `finish_reason`; `tool_calls` maps to `"tool_calls"`, and `content_filter` maps to `"error"`).
- **Non-transient recovery & distinct presentation:** `RecoveryPolicy` treats `kCancelled` as non-transient (never retried or compacted), interrupted tools commit `"Operation aborted"` results preserving partial output, TUI renders abort details without an `"Error:"` prefix, and headless `pike exec` exits non-zero with the abort detail on `stderr`.

## Considered Options

- **Three-channel layer-0 `Result<T>`.** Rejected: forces every low-level caller to handle three channels for a distinction that only exists at the Prompt Run contract boundary.
- **Error-outranks-cancellation priority.** Rejected: motivated by cross-thread races that do not exist on Pike's single-threaded reactor.
