# Pike Host Protocol

Pike exposes a single versioned, transport-agnostic, strictly `snake_case` NDJSON **Host Protocol** (`protocol_version: 1`) connecting an **External Host** to a **Session Channel**, shared identically by:

- **Stdio**: `pike --mode host [OPTIONS]`
- **Resident Daemon (`AF_UNIX`)**: `daemon_attach` on a private Unix domain socket started via `pike daemon start --socket <path>`

Both transports share the unified `SessionSpec` **Wire Struct** (also used by `SessionChannel::Open` and CLI `--daemon`).

## Frame Envelopes

Every NDJSON line is a JSON object carrying `"type"`:

1. `request` (External Host → Pike): `{"type":"request","id":"...","command":"...","params":{...}}`
2. `response` (Pike → External Host): `{"type":"response","id":"...","command":"...","success":true,"data":{...}}` or `{"type":"response","id":"...","command":"...","success":false,"error_code":"...","error":"..."}`
3. `event` (Pike → External Host):
   - `"event":"snapshot"`: initial **Read Model** snapshot scoped by `history_projection` (`"full"` | `"active_window"` | `"metadata_only"`)
   - `"event":"patch"`: monotonically numbered `ReadModelPatch` delta (`revision = previous + 1`)
   - `"event":"interaction_cancelled"`: cancellation notification when an active `host_request` settles via policy change, **Interrupt**, or disconnect
4. `host_request` (Pike → External Host): bidirectional mid-run pause for `tool_approval`, `mcp_elicitation`, `structured_question`, or `mcp_auth_refresh`
5. `host_response` (External Host → Pike): reply correlated to a `host_request.id`

## Handshake and Capabilities

`initialize` (stdio), `daemon_attach` (**Resident Daemon**), `daemon_ping`, and `pike probe --json` / `daemon_probe` all advertise `pike_version`, `protocol_version: 1`, and the same honest `capabilities[]` feature-flag array. Incompatible major versions fail fast with `error_code: "protocol_error"`.

- **Milestone 1 capabilities**: `host_protocol_v1`, `scoped_history_projection`, `execution_policy`, `tool_approval`, `mcp_elicitation`, `ephemeral_mcp`, `reconcile_mcp_servers`, `mcp_auth_refresh`, `native_turn_id`, `native_resume`, `active_steering`, `live_tool_call_delta`, `cache_policy`, `dual_scope_telemetry`, `project_trust`.
- **Milestone 2 additive capabilities (`protocol_version: 1`)**:
  - `plan_mode`: session-scoped **Plan Mode**, `set_plan_mode`, `/plan`, and read-only **Tool Pipeline** ceiling (`ADR-0006`).
  - `structured_questions`: `ask_user` **Structured Question** **Interaction Requests**, `host_request(structured_question)`, validation retries, and cancellation (`ADR-0006`).
  - `branch_rollback`: durable in-place `switch_branch` rollback by `turn_id` or `null` pre-genesis target with full branch-replay state (`ADR-0007`).
  - `fork_session`: snapshot-safe concurrent `daemon_fork_session` / `fork_session` supporting `up_to_turn_id`, `up_to_entry_id`, and `target_cwd` (`ADR-0007`).
  - `context_handoff`: atomic, idempotent `inject_history` **Context Handoff** records (`ADR-0007`).

## Scoped History Projection and On-Demand Hydration

- `full`: full **Read Model** `records`, `lineage`, and `labels`
- `active_window`: effective post-compaction active-branch window
- `metadata_only`: empty `records`/`lineage`/`labels` arrays alongside `record_count`, `retained_turn_ids`, `active_cursor`, `has_committed_genesis`, `plan_mode`, `todo_list`, `proposed_plan`, runtime/MCP/trust state, `pending_interactions`, active tools, and `turn_settled`

Routine `daemon_attach` connections can stay lightweight on `metadata_only` and call `get_history` on demand to invoke `EnsureFullHistoryLoaded()` and receive the full active-branch **Read Model** snapshot (`history_projection: "full"`, `has_deferred_prefix: false`, complete `records`, `lineage`, `labels`, and open `pending_interactions`) without changing the attachment's default projection mode.

## Plan Mode, Planning Tools, and Structured Questions (`ADR-0006`)

### Plan Mode

- **Initial state**: `SessionSpec.plan_mode` (boolean, default `false`).
- **Live toggle command**: `set_plan_mode` (`params`: `{ "plan_mode": bool }`) returns `{ "plan_mode": bool, "changed": bool }` and emits a `plan_mode_changed` patch (`{ "kind": "plan_mode_changed", "plan_mode": bool }`) and an append-only **Runtime Context Delta** (`kind: "plan_mode_changed"`) only on actual state transitions, preserving frozen **Session Genesis** (`ADR-0005`). If **Context Compaction** commits while `plan_mode` is active, Pike re-emits an active **Plan Mode** **Runtime Context Delta** after the **Compaction Boundary**.
- **Built-in slash command**: `/plan` toggles `plan_mode` without starting a **Prompt Run**; `/plan on` and `/plan off` set it explicitly; `/plan <prompt>` enables `plan_mode` and runs `<prompt>`. Built-in commands (`plan`, `compact`) are advertised in `get_commands` and workspace `slash_commands`.
- **Read-only ceiling**: strictly overrides **Execution Policy** (`ADR-0004`) while active—workspace mutating tools (`write`, `edit`, `edit_many`) hard-deny with a structured error; `bash` downgrades to mandatory **Tool Approval** interactively (and hard-denies non-interactively); nested **Script Execution** calls obey the same gate; MCP tools default to allowing only `readOnlyHint == true` and read-only resource tools unless exempted via `allow_in_plan_mode: true` in **Execution Policy**.

### Task Checklist and Streaming Proposed Plan

- `update_todo` and `propose_plan` are immutable genesis-declared `model-only` tools (declared top-level even in `codemode.mode == "only"`, rejected from nested **Script Execution**, available in default and **Plan Mode**).
- `update_todo` persists the ordered **Task Checklist** in `ToolExecutionRecord.details_json` (zero sidecar files), updates `ReadModel.todo_list`, and emits `todo_list_updated` (`{ "kind": "todo_list_updated", "explanation"?: string, "items": [{ "id"?: string, "text": string, "status": "pending" | "in_progress" | "completed" }] }`).
- `propose_plan` streams incremental Markdown during `StreamTurn` via `proposed_plan_delta` (`{ "kind": "proposed_plan_delta", "plan_id": "<tool_call_id>", "title"?: string, "markdown_delta": string, "plan_markdown": string, "streaming": true }`), commits authoritative `proposed_plan_committed` (`"streaming": false`) on execution, updates `ReadModel.proposed_plan`, and settles immediately without blocking on a modal **Interaction Request**.

### Structured Questions

- `ask_user` is a genesis-declared `model-only` tool that suspends on **Session Coordinator**'s unified FIFO `pending_interactions` queue, emitting `interaction_opened` (`kind: "structured_question"`) and `host_request` (`kind: "structured_question"`, `interaction_id`, `tool_call_id`, `payload: { questions: [...] }`).
- The **External Host** resolves it via `host_response` (correlated to `host_request.id`) or `resolve_interaction` (`kind: "structured_question"`):
  - Answered: `{ "outcome": "answered", "answers": [{ "question_id": string, "selected_values": string[], "custom_text"?: string }] }`.
  - Cancelled: `{ "outcome": "cancelled" }` triggers **Interrupt** → **Aborted**, emitting `interaction_cancelled` (`kind: "structured_question"`) and `run_finished` (`outcome: "aborted"`).
- **Headless Core** validates answers before popping the pending interaction (`question_id`, `required`, `min_selections`, `allow_custom_answer == false`). Invalid answers return `error_code: "validation_error"` and leave the interaction open in `pending_interactions` so the **External Host** can retry on the same `host_request.id`.

## Command Execution (`bash`, `ADR-0011`)

- `bash` uses a synchronous contract: `{ "command": string, "timeout"?: number }`. There is no `background` parameter, no `bash_stop` tool, and no default timeout; an explicit positive `timeout` (in seconds) bounds execution before the process group is terminated (`SIGTERM` → grace → `SIGKILL`).
- Tool results carry bounded sanitized output (spilling overflow to disk) and body-free `BashDetailsWire` metadata (`execution_stop`, `exit_code`/`signal`, `wall_time_ms`, optional `timeout_ms`, and spill metadata).

## Branch Rollback, Snapshot Fork, Context Handoff, and Compaction (`ADR-0007`)

### Durable In-Place Branch Rollback (`switch_branch`)

- `switch_branch` accepts `record_id` (including explicit `null` or empty string for pre-genesis thread start) or `turn_id` (resolving to the last committed record of that **Prompt Run** on the active lineage) and optional branch-summary parameters.
- Appends a durable **Branch Head** record (`type: "branch_head"`, `target_id: "<record_id>" | null`) to the same **Session Locator** so rollback survives eviction and restart, and emits `branch_switched` with full branch-replayed state (`active_cursor`, `lineage`, `session_name`, `provider`, `model`, `thinking_level`, `plan_mode`, `todo_list`, `proposed_plan`, `compaction_count`).

### Snapshot-Safe Concurrent Fork (`daemon_fork_session` / `fork_session`)

- **Resident Daemon** control RPC `daemon_fork_session` (requiring `source_key` or `source_locator`) and attached **Host Protocol** command `fork_session` (defaulting to the attached session when source fields are omitted) accept optional `up_to_turn_id` or `up_to_entry_id` (mutually exclusive) and optional `target_cwd`.
- Reads the immutable committed prefix from the hosted session's in-memory **Conversation History** (hydrating deferred pre-compaction segments via read-only `pread` without blocking, mutating, or interrupting an active **Prompt Run**) or from disk when unhosted, atomically creates a new JSONL session with `parent_session` and `cwd = target_cwd` while preserving frozen **Session Genesis**, and returns `{ "session_id": string, "session_locator": string, "active_cursor": string | null }`.

### Atomic Context Handoff (`inject_history`)

- `inject_history` (`params`: `{ "handoff_id"?: string, "context"?: string, "messages": [{ "role": "user" | "assistant", "text": string }] }`) atomically appends a `context_handoff` **Conversation Record** and returns `{ "record_id": string, "deduplicated": bool, "active_cursor": string }`.
- Re-submitting an existing `handoff_id` on the active lineage succeeds as an idempotent no-op with `deduplicated: true`. **Context Compiler** expands `context_handoff` into ordered multi-turn messages after frozen **Session Genesis** without mutating the operator's first prompt.

### Unified Context Compaction (`compact_session` / `/compact`)

- `compact_session` (`params`: `{ "instructions"?: string }`) and built-in `/compact [instructions]` trigger manual **Context Compaction**; proactive threshold and reactive overflow compactions share the same unified patch stream:
  - `compaction_started`: `{ "kind": "compaction_started", "reason": "manual" | "threshold" | "overflow", "trigger": "manual" | "proactive" | "reactive", "compaction_attempt": int, "error_code"?: string }`
  - `compaction_completed`: `{ "kind": "compaction_completed", "status": "completed" | "noop" | "failed", "trigger": "manual" | "proactive" | "reactive", "before_tokens": int, "after_tokens": int, "summary": string, "compacted_record_count": int, "kept_record_count": int, "first_kept_record_id"?: string, "error"?: string }`
- Manual compaction on an already-compact branch returns success with `status: "noop"` and emits `compaction_completed` (`status: "noop"`, `trigger: "manual"`).

## Offline-First JSON Probe and Workspace Snapshot

Pike exposes one unified, trust-free, offline-first `snake_case` **Wire Struct** probe contract across CLI and **Resident Daemon** control RPCs (`ADR-0008`):

- **CLI**: `pike probe --json [--refresh] [--offline] [--cwd <dir>]`
- **Daemon global probe**: `daemon_probe` (`params`: `{ "refresh"?: bool, "offline"?: bool, "cwd"?: string, "project_trust_override"?: bool }`) — returns the identical `ProbeResultWire` payload under `response.data` and reloads `config.json`, **Provider Credential Store** (`provider-credentials.json`), local catalog cache, and `trust.json` live without restarting the daemon.
- **Daemon workspace snapshot**: `daemon_workspace_snapshot` (`params`: `{ "cwd": string, "refresh"?: bool, "offline"?: bool, "project_trust_override"?: bool }`) — evaluates **Project Trust** non-interactively (`has_ui: false`), lists undecided `.pike/` resources without auto-trusting, returns workspace `skills` and `slash_commands` (including built-ins), and populates `workspace_models` only when a trusted `<cwd>/.pike/config.json` alters the effective catalog.

Default probes run strictly workspace-free (when `cwd` is omitted) with zero network I/O whenever ready providers already have cached or declared models (bounding cold probes for uncached, undeclared ready routes to 1.5 s). Explicit `--refresh` / `refresh: true` performs conditional ETag `If-None-Match` `GET /models` discovery and atomically updates `<state_dir>/model-catalog-cache.json`. Non-`0600` credential store files fail closed on stored keys and emit a structured `credential_store_permissions` warning diagnostic with the `chmod 600` remediation command.

## Golden Transcripts and Probe Fixtures

Deterministic Milestone 1 and Milestone 2 **Mock Adapter** **Host Protocol** transcripts and probe fixtures live under `tests/fixtures/host_protocol/`:

- `01_handshake_and_turn_streaming.jsonl`: stdio `initialize`, `set_cache_policy`, `ToolCallDelta`, and `cache_write_1h` telemetry
- `02_approvals_and_elicitation.jsonl`: `tool_approval` accept/decline/cancel and `mcp_elicitation` round-trip
- `03_steering_interrupt_and_resume.jsonl`: pre-commit `prompt_dropped`, `has_turn_on_active_branch`, active `steer_prompt`, and `resume_run`
- `04_mcp_auth_refresh.jsonl`: **Resident Daemon** `metadata_only` `daemon_attach`, `mcp_auth_refresh`, and `reconcile_mcp_servers`
- `05_probe_ready_catalog.json`: `pike probe --json` ready multi-provider catalog and full M1 + M2 `capabilities[]`
- `06_probe_unauthenticated_and_0600_warning.json`: unauthenticated probe and `0600` **Provider Credential Store** warning diagnostic
- `07_daemon_workspace_snapshot_undecided_and_trusted.jsonl`: `daemon_probe` and undecided → trusted `daemon_workspace_snapshot`
- `08_plan_mode_and_read_only_ceiling.jsonl`: `set_plan_mode`, `/plan [on|off|<prompt>]`, `plan_mode_changed`, `metadata_only` `plan_mode` projection, and read-only ceiling (`write` hard-deny, `bash` mandatory approval)
- `09_planning_tools_and_structured_questions.jsonl`: `update_todo` (`todo_list_updated`), chunked streaming `propose_plan` (`proposed_plan_delta` + `proposed_plan_committed`), and `ask_user` (`host_request(structured_question)`, `validation_error` retry, valid answer, and cancel-to-**Aborted**)
- `10_branch_rollback_and_restart_durability.jsonl`: durable in-place `switch_branch` rollback by `turn_id` (with full branch-replay `branch_switched`) and `null` pre-genesis rollback persisting across restart
- `11_concurrent_fork_and_context_handoff.jsonl`: `daemon_ping` + `daemon_attach` M2 capabilities, idempotent `inject_history` **Context Handoff**, and concurrent mid-run `daemon_fork_session` / `fork_session` with `up_to_turn_id` and `target_cwd`
- `12_compaction_and_full_history_hydration.jsonl`: `metadata_only` `daemon_attach`, manual `noop` and `completed` **Context Compaction** (`compact_session` and `/compact`), and on-demand full history hydration (`get_history`)

All golden fixtures are verified byte-for-byte against live `pike` output on every `./scripts/check.sh` run. Regenerate them directly from `pike` (or a caller-supplied `PIKE_BIN`) via `./scripts/update_host_golden.sh` (or `PIKE_UPDATE_GOLDEN=1`).
