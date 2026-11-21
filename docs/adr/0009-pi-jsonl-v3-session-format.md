# Adopt pi JSONL v3 as the Authoritative Session Format

Status: accepted

## Context

Pike currently persists Conversation Records to a SQLite WAL database (`sessions.db`) via a vendored `sqlite3` target (`pike_sqlite3`). Under [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md), Pike aligns its external contracts and on-disk formats 100% with `pi`, where sessions are append-only JSONL v3 files (`<agent-dir>/sessions/--<encoded-cwd>--/<timestamp>_<session-id>.jsonl`) referenced directly by `--session <path|id>`, `--session-dir`, `--fork <path|id>`, `--export <input>`, `/import`, and RPC `sessionFile` / `switch_session(sessionPath)`.

Because [ADR-0004](./0004-three-stage-message-model-and-single-read-model.md) already decoupled the in-memory `ConversationHistory` tree from `JournalWriter`, the storage engine can be swapped without leaking persistence details into `pike_ai`, `pike_tools`, or frontends.

## Decision

Adopt **`pi` Session Format v3 (`.jsonl`)** as Pike's sole authoritative durable session format and retire SQLite WAL (`pike_sqlite3`) as the session store.

### Storage layout and entry compatibility

- Sessions live at `<agent-dir>/sessions/--<encoded-cwd>--/<timestamp>_<session-id>.jsonl`, where `<encoded-cwd>` strips the leading path separator and replaces `/`, `\`, and `:` with `-`, matching `pi`. `PIKE_SESSION_DIR` and `--session-dir` override the base directory; `--no-session` runs strictly in memory.
- Every JSONL file begins with a `session` header (`version: 3`, `id`, ISO-8601 `timestamp`, `cwd`, and optional `parentSession`), followed by tree-linked entries (`id`, `parentId`, `timestamp`) covering all `pi` v3 entry types:
  - `message` (`system` with incremental `sections` / `toolsAdded` / `toolsRemoved` deltas, `user`, `assistant`, `toolResult`, `bashExecution`),
  - `model_change`, `thinking_level_change`, `usage`,
  - `compaction` (`summary`, `firstKeptEntryId`, `tokensBefore`, optional `systemMessage`, `usage`, `details`),
  - `context_edit`, `branch_summary`, `label`, `session_info`,
  - `custom` (including `codemode-store` branch-scoped state) and `custom_message`.
- Unknown `custom` / `custom_message` / future entry types written by `pi` (for example extension state) are preserved losslessly on load and tree traversal so sessions remain bidirectionally interchangeable between `pi` and `pike`.
- Lazy creation discipline (no empty session file created before the first committed Conversation Record) is preserved.

### Interaction with ADR-0007 (`RunOutcome` and `stopReason`)

[ADR-0007](./0007-cancellation-first-class-terminal-outcome.md)'s contract-layer rules remain accepted: `RunOutcome` (`completed` / `aborted` / `error`), `FinishReason`, the total `PiStopReason(finish_reason, outcome)` mapping, cancellation precedence over in-flight errors, in-flight `"Operation aborted"` tool results, recovery policy, and frontend presentation do not change.

Only ADR-0007's on-disk journal encoding is superseded by this ADR: instead of persisting a pike-only `kind = "run_outcome"` SQLite record, the JSONL v3 `JournalWriter` writes `stopReason` (derived via `PiStopReason(finish_reason, outcome)`) and optional `errorMessage` directly on the persisted `assistant` `message` entry — including empty-content aborted or failed turns — matching `pi` JSONL v3 verbatim.

## Considered options

- **Keep SQLite WAL and add `/export` / `/import` JSONL converters.** Rejected: breaks direct interoperability for `--session <path>`, `--fork <path>`, `PIKE_SESSION_FILE`, RPC `sessionFile`, and live inspection tools that read `.jsonl` files directly.
- **Dual-write SQLite WAL alongside JSONL v3.** Rejected: introduces two sources of truth, sync/crash-divergence failure modes, and retains the vendored `sqlite3` compilation cost without solving a real problem for local session lists.

## Consequences

- Once the JSONL v3 `JournalWriter` and `SessionDirectory` land, `pike_sqlite3` is removed from `CMakeLists.txt`, `cmake/Dependencies.cmake`, `docs/module-dependencies.md`, `scripts/check_architecture_rules.py`, and [ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md), simplifying the build and removing `<sqlite3.h>` from header-hygiene tracking.
- Session listing (`/resume`) scans session headers directly from `<agent-dir>/sessions/` (or an explicit `--session-dir`) with no external index database; an ephemeral rebuildable cache may only be added later if profiling proves scanning is a bottleneck.
- `ConversationHistory` and `ContextCompiler` expand to model `pi` v3 entries (`system` deltas, `model_change`, `thinking_level_change`, `usage`, `context_edit`, `label`, `session_info`, `custom` / `custom_message`).
- Existing `0.1.0` SQLite `sessions.db` files are not automatically migrated.
