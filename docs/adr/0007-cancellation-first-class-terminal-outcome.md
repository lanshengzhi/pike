# Cancellation as a First-Class Terminal Outcome

Status: accepted (on-disk journal encoding superseded by [ADR-0009](./0009-pi-jsonl-v3-session-format.md); TUI abort presentation amended under [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md); contract-layer `RunOutcome`, `PiStopReason`, recovery, in-flight tool, and print-mode rules remain binding)

Pike's external behavior must remain a subset of pi's (`/home/lansy/Work/github/pi`). pi models an
interrupted run as a distinct terminal outcome — `aborted`, a peer of `error` — while pike encoded
it as a failed run carrying a magic `Cancelled` error code. This ADR records the decided contract
and the alternatives that were rejected.

## Context

pi's contract, which pike must match externally:

- `StopReason` is a flat enum where `aborted` is a peer of `error`
  (`packages/ai/src/types.ts:497`).
- The turn-end activity outcome is `completed | aborted | error`
  (`packages/coding-agent/src/core/extensions/types.ts:991`,
  `agent-session.ts:916`).
- Cancellation wins over an in-flight real error, and that error is preserved as
  `errorMessage` (`packages/ai/src/api/anthropic-messages.ts:1168-1169`).
- In-flight tool calls record "Operation aborted" results and the aborted turn is
  persisted (`packages/agent/src/agent-loop.ts:626`); downstream special-cases aborted
  (`cache-warmer.ts:264`, `compaction/compaction.ts:152`).
- Print mode treats an aborted final answer like an error for exit purposes: non-zero
  exit with one stderr line (`packages/coding-agent/src/modes/print-mode.ts:154`).

Before this change, pike's `InterruptRun` resolved the pending provider stream as
`Error{kCancelled}`, the Turn Engine unconditionally turned that into
`Fail(kCancelled, ...)`, and `RunFinished{success=false, error_code="Cancelled"}` rendered in the
TUI as an error status line. `RecoveryPolicy` treated `kCancelled` as terminal only through the
`IsTransient` default fall-through, and an in-flight real error that raced with an interrupt was
dropped.

## Decision

### Three terminal outcomes at the contract layer only

A Prompt Run ends **completed**, **aborted**, or **error** (`pike::session::RunOutcome`). The
external word for an interrupted run is `aborted` (pi's). `pike::Result` stays two-channel with
`kCancelled` as its reserved layer-0 cancellation code — layer-0 is not re-plumbed; the outcome is
derived where the run's terminal state is already observed:

- `ClassifyRunOutcome(terminal_error, interrupt_requested)` in `RunOutcome.hpp` is the one
  classification rule, called by the Session Coordinator. An interrupt requested during the run
  makes even a real provider failure end **aborted**, with that error preserved as the outcome's
  detail (pi's precedence; `kotatsu`'s "real errors outrank cancellation" is explicitly rejected —
  its motivation is cross-thread races, which single-threaded pike does not have). The reserved
  `kCancelled` code classifies as aborted even without an observed interrupt flag, replacing the
  old failed-run-with-`Cancelled` encoding.
- The Turn Engine keeps the two-channel contract but stops dropping the in-flight error: an
  interrupt during recovery backoff returns the real error that started the backoff, and a new
  interrupt boundary at the top of the turn loop ends the run before the next model request
  (exactly where pi's loop sees the aborted signal and stops), so in-flight tool results already
  committed are never followed by another request.

### Final `RunFinished` shape

```cpp
struct RunFinished {
  RunOutcome outcome{RunOutcome::kCompleted};   // replaces the success bool
  std::string error_code{};                    // outcome detail: the error
  std::string error_message{};                 // identity for error, the
                                               // preserved in-flight error or
                                               // cancellation site for aborted
  pike::ai::FinishReason finish_reason{};      // dual field, stays
};
```

`success` is *replaced* (not derived): a redundant bool next to a three-valued enum is a second
encoding of the same fact, and every consumer already switches on the payload. `finish_reason`
stays as the second half of the dual field. The Read Model Base gains `last_outcome`; an aborted
run clears `last_error_code`/`last_error_message` because an aborted run is not a failure — the
detail rides the patch and the journal marker instead.

### Dual field plus a total mapping (C2)

The journal does **not** mirror pi's single-field `stopReason` shape. Both fields are kept, and
the pure total mapping `PiStopReason(finish_reason, outcome)` derives pi's word for every pair:

| (finish_reason, outcome) | completed | aborted | error |
|---|---|---|---|
| stop | `stop` | `aborted` | `error` |
| length | `length` | `aborted` | `error` |
| tool_calls | `toolUse` | `aborted` | `error` |
| content_filter | `error` | `aborted` | `error` |

Aborted and error outrank the finish reason; a completed run reports the final turn's own reason,
with a content-filter stop mapping to pi's `error` (`openai-completions.ts:1577`). `pending` is
pi's pre-terminal state and `deferred` a capability pike does not implement, so the mapping never
produces either. The full pair corpus is byte-frozen in
`tests/session/RunOutcomeTest.cpp` — the same lock pattern the Tool Schema derivation used
(`51c7bb1`) — and the production switches carry no `default` arm, so a new enum value fails the
build until the mapping and the frozen corpus are consciously extended.

### The journal mirrors the outcome

A new `RunOutcomeRecord` Conversation Record (`kind = "run_outcome"`, fields `outcome`,
`finish_reason`, `error_code`, `error_message` in the `RunOutcomeName`/`FinishReasonName` wire
vocabulary) is committed journal-first before the `RunFinished` patch — the same discipline as
every durable fact — so aborted and failed runs are distinguishable in the record shape.
It is committed only when the run committed at least one record: a run that ends before its
first commit still journals nothing, preserving the no-empty-session discipline (T09), while a
run with records ends with its outcome durable, matching pi's persisted aborted turns.

The marker is session bookkeeping, not conversation content: the Context Compiler never makes it
model-visible, and compaction digests skip it like boundary summaries.

### In-flight tool parity

On interrupt, `ProcDriver::ExitReason::kCancelled` records the aborted tool result with pi's
"Operation aborted" and keeps the partial output in the content; the `ToolExecutionRecord` is
committed through the ordinary journal-first path, so no call is left without a result
(pi `agent-loop.ts:626`).

### Frontends

Under [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md) (Pi TUI visual parity), the TUI retires the legacy `aborted> ` scrollback prefix and renders an aborted assistant turn (and fallback aborted notice when no terminal assistant record was committed) with `"Operation aborted"` (or the preserved custom detail) styled in `ThemeToken::kError` alongside the single-word `aborted` status — while keeping `RunOutcome::kAborted` / `stopReason: "aborted"` distinct from `error` in the session contract and without prepending `"Error: "`. Print mode matches pi's print mode: aborted exits non-zero with the outcome detail on stderr rather than an `Error[..]` failure report.

### `RecoveryPolicy`

`kCancelled` is stated as an explicit non-transient case instead of relying on the default
fall-through: an interrupt is terminal by contract and is never retried or compacted away.

## Rejected alternatives

- **kotatsu's error priority** ("real errors outrank cancellation"): rejected — its motivation is
  cross-thread races between the cancel signal and error propagation. pike is single-threaded;
  the interrupt flag is read on the same thread that classifies the outcome, so cancellation can
  win deterministically and the error still be preserved as detail.
- **Layer-0 three-channel `Result`**: re-plumbing `pike::Result` into a
  completed/aborted/error tri-state would touch every call site in every layer for a fact only
  the session contract needs. The two-channel result keeps `kCancelled` reserved; the outcome is
  a contract-layer derivation.
- **`cancellation_source`/token machinery**: non-goal. The single-threaded reactor makes a polled
  `interrupt_requested` flag in the Read Model state a complete and deterministic interrupt
  representation; thread-safe tokens, coroutines, and cancellation registries would add machinery
  for behavior pi does not exhibit.
- **Journal mirroring pi's single-field shape** (a stopReason field on the assistant record):
  rejected in favor of the dual field plus total mapping, so the journal keeps pike's native
  vocabulary and the pi derivation lives in one tested pure function instead of being baked into
  every persisted record.
