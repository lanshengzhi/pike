# Pike Host Protocol

Pike exposes a single versioned, transport-agnostic, strictly `snake_case` NDJSON **Host Protocol** (`protocol_version: 1`) connecting an **External Host** to a **Session Channel**, shared identically by:

- **Stdio**: `pike --mode host [OPTIONS]`
- **Resident Daemon (`AF_UNIX`)**: `daemon_attach` on a private Unix domain socket started via `pike daemon start --socket <path>`

Both transports share the unified **Session Spec** (`session_spec`) **Wire Struct** (also used directly by `SessionChannel::Open`, CLI `--daemon`, `daemon_run`, and `daemon_open_session`; legacy top-level flat session fields are rejected). Omitted fields in `session_spec` inherit `pike daemon start` defaults, and reusing a keyed **Resident Session** hot-applies mutable runtime overrides (`model`, `thinking`, `cache_retention`, `prompt_cache_scope`, `execution_policy`, `session_name`, `history_projection`) while failing fast on any immutable creation-field drift (including `cwd`, `shell_env`, `explicit_mcp_servers`, `disabled_skills`, `offline`, `allow_interactions`, and resource/tool flags). `session_spec.hooks_config_path` must be an absolute path: a relative or `~` path fails with `invalid_argument`.

## Frame Envelopes

Every NDJSON line is a JSON object carrying `"type"`:

1. `request` (External Host → Pike): `{"type":"request","id":"...","command":"...","params":{...}}`
2. `response` (Pike → External Host): `{"type":"response","id":"...","command":"...","success":true,"data":{...}}` or `{"type":"response","id":"...","command":"...","success":false,"error_code":"...","error":"..."}`
3. `event` (Pike → External Host):
   - `"event":"snapshot"`: initial **Read Model** snapshot scoped by `history_projection` (`"full"` | `"active_window"` | `"metadata_only"`)
   - `"event":"patch"`: monotonically numbered `ReadModelPatch` delta (`revision = previous + 1`)
   - `"event":"interaction_cancelled"`: cancellation notification when an active `host_request` settles via policy change, **Interrupt**, disconnect, or the MCP server withdrawing its question
4. `host_request` (Pike → External Host): a question for `tool_approval`, `mcp_elicitation`, or `mcp_auth_refresh`. An `mcp_elicitation` can arrive or stay open while no prompt runs; `run_finished` does not close it, and while it is open that server's requests do not time out, nor does a `codemode` script that waits for one. Only form mode is forwarded: Pike answers `"mode":"url"` with `-32602`
5. `host_response` (External Host → Pike): reply correlated to a `host_request.id`

## Handshake and Capabilities

`initialize` (stdio), `daemon_attach` (**Resident Daemon**), `daemon_ping`, and `pike probe --json` / `daemon_probe` all advertise `pike_version`, `protocol_version: 1`, and the same honest `capabilities[]` feature-flag array. Incompatible major versions fail fast with `error_code: "protocol_error"`.

- **Milestone 1 capabilities**: `host_protocol_v1`, `scoped_history_projection`, `execution_policy`, `tool_approval`, `mcp_elicitation`, `ephemeral_mcp`, `reconcile_mcp_servers`, `mcp_auth_refresh`, `native_turn_id`, `native_resume`, `active_steering`, `live_tool_call_delta`, `cache_policy`, `dual_scope_telemetry`, `project_trust`.
- **Milestone 2 additive capabilities (`protocol_version: 1`)**:
  - `branch_rollback`: durable in-place `switch_branch` rollback by `turn_id` or `null` pre-genesis target with full branch-replay state (`ADR-0007`).
  - `fork_session`: snapshot-safe concurrent `daemon_fork_session` / `fork_session` supporting `up_to_turn_id`, `up_to_entry_id`, and `target_cwd` (`ADR-0007`).
  - `context_handoff`: atomic, idempotent `inject_history` **Context Handoff** records (`ADR-0007`).

## Scoped History Projection and On-Demand Hydration

- `full`: full **Read Model** `records`, `lineage`, and `labels`
- `active_window`: effective post-compaction active-branch window
- `metadata_only`: empty `records`/`lineage`/`labels` arrays alongside `record_count`, `retained_turn_ids`, `active_cursor`, `has_committed_genesis`, runtime/MCP/trust state, `pending_interactions`, active tools, and `turn_settled`

Routine `daemon_attach` connections can stay lightweight on `metadata_only` and call `get_history` on demand to invoke `EnsureFullHistoryLoaded()` and receive the full active-branch **Read Model** snapshot (`history_projection: "full"`, `has_deferred_prefix: false`, complete `records`, `lineage`, `labels`, and open `pending_interactions`) without changing the attachment's default projection mode.

## Unified Attachments and Media Blob Store (`ADR-0009`)

- **Prompt submission (`submit_prompt`, `steer_prompt`, `follow_up_prompt`)**:
  - `params`: `{ "prompt"?: string, "attachments"?: AttachmentInput[], "invoked_skills"?: string[], "delivery"?: "steer" | "follow_up", "reject_if_busy"?: bool }` (with **External Hosts** mapping `startTurn` to `submit_prompt` with `reject_if_busy: true` and `steerTurn` to `steer_prompt`; `daemon_run` and `daemon_generate_text` accept the same `attachments[]` shape).
  - Each `AttachmentInput` **Wire Struct** carries `{ "path"?: string, "data"?: string, "mime_type"?: string, "filename"?: string }`, where `path` (local regular file) and `data` (inline Base64 or `data:...;base64,...` URL) are mutually exclusive.
- **Validation and content-addressed storage**:
  - Magic-byte detection accepts `image/png` (non-APNG), `image/jpeg` (non-JPEG-LS), `image/gif`, `image/webp` (rejecting `image/bmp` and unrecognized formats) and `application/pdf` (`%PDF-`).
  - Limits enforced per turn: `≤ 10 MiB` per image, `≤ 20 MiB` per PDF, `≤ 100` attachments per turn, `≤ 80 MiB` total image bytes per turn, and SHA-256 deduplication.
  - Zero inline Base64 in JSONL or **Read Model**: accepted bytes are persisted atomically (mode `0600`) in `<data_dir>/blobs/<sha256>` (**Media Blob Store**, or held in memory for `in_memory` sessions). `UserPromptRecord.attachments[]` in JSONL v4 and **Read Model** snapshots/patches carry only lightweight `MediaRef` metadata (`{ "sha256": string, "mime_type": string, "byte_size": int, "filename"?: string, "page_count"?: int }`), while `queued_prompts[]` project `attachment_count`.
- **Modality gating and active-window budget downgrade**:
  - `ModelInfo` tracks explicit `input_modalities_provenance` (`declared`, `discovered`, `cached`, `heuristic`, or `unknown`). On submission, when provenance is known and the active model lacks image or document support, media-only prompts fail fast (`error_code: "invalid_argument"`), whereas mixed text+media prompts strip unsupported inline attachments, append a text reference (`[Image attachment: ...]` / `[PDF attachment: ...]`), and emit a `media` warning diagnostic; `unknown` provenance passes through to upstream.
  - During **Context Compiler** hydration of active-window `MediaRef` entries, blobs are read lazily from **Media Blob Store** (degrading to `[Attachment unavailable: <filename>]` if missing). On historical replay (e.g., after a model switch) or when targeting `openai_chat_completions` for PDFs, unsupported media blocks degrade to compact text placeholders. Active-window media exceeding `100` PDF pages, `24 MiB` encoded Base64 bytes, or an unparseable uncompressed PDF page count downgrade to text references with a non-blocking notice.

## Execution Policy and Read-Only `extra_read_roots` (`ADR-0004`, `ADR-0009`)

- `ExecutionPolicy` (`session_spec.execution_policy` and hot-switchable `set_execution_policy`) governs direct, deferred `tool_call`, and nested `codemode` tool calls via per-category dispositions (`read_workspace`, `read_outside_workspace`, `edit_workspace`, `edit_outside_workspace`, `bash`, `mcp_read_only`, `mcp_mutating`, `other_dynamic`), `mcp_server_rules`, `tool_rules`, `preset`, writable `extra_roots[]`, and read-only `extra_read_roots[]`.
- `tool_rules` keys are tool names; an explicit rule replaces the per-category disposition for that tool. A multi-file call is also judged as the single-file tools it acts as: `read_many` as `read`, `edit_many` entries with `edits` as `edit`, and `edit_many` entries with `content` as `write`. Rules named `read_many` / `edit_many` still apply, the strictest result wins (`deny` > `ask` > `allow`), and absent rules do not take part. For example, `{"edit": "deny", "edit_many": "allow"}` denies every `edit_many` call that carries `edits`.
- Every root is canonicalized via `realpath` (invalid roots fail closed). Read tools (`read`, `grep`, `find`, `ls`, `read_many`) targeting paths inside `extra_read_roots` evaluate as `read_workspace`, while write/edit tools (`write`, `edit`, `edit_many`) targeting paths only in `extra_read_roots` (outside `cwd` and `extra_roots`) still evaluate as `edit_outside_workspace`.

## Session Settings (`ADR-0012`)

- **One event**: `session_settings_changed` reports every change to `provider`, `model`, `thinking_level`, `cache_retention`, `prompt_cache_scope`, `steering_mode`, `follow_up_mode`, `auto_compaction_enabled`, or `auto_retry_enabled`, except that `branch_switched` and `session_replaced` carry the model and thinking level they move to. It carries only the fields that changed, all in one patch. The `model_change` and `thinking_level_change` records that follow it in history repeat the same values.
- `resources_reloaded` reports files on disk and no longer carries or implies these values. A host that derived them from `resources_reloaded.resources.settings` must read `session_settings_changed` instead.
- `set_auto_retry`, `set_auto_compaction`, `set_queue_mode`, and `set_cache_policy` affect this session only. They survive `reload`, outrank `config.json`, and never write to it. They are not stored in history and end with the session: after `new_session`, `resume_session`, `fork_session`, `clone_session`, or `import_session`, the values come from `config.json` again and a `session_settings_changed` patch reports any difference.
- `thinking_level` is always the level in effect, clamped to the active model. A `thinking_level_change` record adds `requested_level` when the user asked for a different one; the next model that supports it gets it back.
- When a session is opened with an existing history, `session_spec.model` and `session_spec.thinking` win over that history. Omit them to continue with what the history recorded.

## Structured Skills and Headless Slash Command Registry (`ADR-0009`)

- Legacy `enable_skill_commands` and `/skill:<name>` prefix expansion are removed.
- **Structured skill invocation and metadata**:
  - Explicit skill invocation uses `invoked_skills[]` on `submit_prompt` / `steer_prompt` / `follow_up_prompt`; **Headless Core** expands each named **Skill** into a `<skill name="..." location="...">` block and records raw operator `text`, `invoked_skills[]`, and `template_name` alongside immutable `expanded_text` on `UserPromptRecord` for deterministic KV-cache replay.
  - Skill entries in `ReadModel.resources.skills[]` and `daemon_workspace_snapshot.skills[]` carry `{ "name": string, "description": string, "display_name"?: string, "short_description"?: string, "file_path": string, "scope": "user" | "project" | "explicit", "disable_model_invocation": bool, "user_invocable": bool }` (parsed from `SKILL.md` frontmatter `display-name`, `short-description`, `disable-model-invocation`, and `user-invocable`).
- **Disabling skills (`session_spec.disabled_skills`, `set_disabled_skills`)**:
  - `set_disabled_skills` (`params`: `{ "disabled_skills": string[] }`, response `data`: `{ "disabled_skills": string[] }`) updates `ReadModel.resources.disabled_skills[]` and emits `resources_reloaded`.
  - Disabled skills are excluded from `<available_skills>` before **Session Genesis**, rejected if passed in future `invoked_skills[]`, and—when changed after **Session Genesis**—recorded lazily on the next inference transition via an atomic tail **Runtime Context Delta** carrying `disabled_skills[]`, a concise note, and `introduced_skills[]` for re-enabled skills whose current entry the model has not seen (without mutating frozen genesis or re-emitting unchanged `<skills>`).
- **Headless Slash Command Registry**:
  - `ReadModel.resources.slash_commands[]`, `get_commands` (`data.commands[]`), and `daemon_workspace_snapshot.slash_commands[]` expose one declarative registry of `{ "name": string, "description": string, "input_hint"?: string, "source": "builtin" | "template", "scope"?: "builtin" | "user" | "project" | "explicit", "file_path"?: string }`.
  - Built-in headless session commands (`compact` with `input_hint: "[instructions]"`, `trust`, `reload`) take strict precedence over same-named **Prompt Templates** (emitting a `command` warning diagnostic), and collisions between **Prompt Templates** and user-invocable **Skills** also emit a `command` warning diagnostic.

## Direct `daemon_generate_text` RPC and `pike generate --json` (`ADR-0009`)

- **Resident Daemon** exposes `daemon_generate_text` (mirrored by standalone `pike generate [--json]`, which reads strict JSON `GenerateTextRequest` from stdin when `--json` is passed without `--prompt`). Single-shot calls execute directly on `ModelRuntime::Inference().Stream(...)` using the daemon's warm `HttpClient` pool with zero session allocation, zero JSONL persistence, and zero `.pike/` config/skill/MCP reads.
- **Request fields (`GenerateTextRequest`)**:
  - `model` (optional string; omitted or `"default"` uses Pike's default model; explicit unknown slugs fail fast)
  - `thinking` (optional string; defaults to `"off"` and clamps via `ModelInfo::ClampThinking`)
  - `system_prompt` (optional string)
  - `prompt` (string; required unless `attachments` is non-empty)
  - `attachments` (optional `AttachmentInput[]`, sharing the same validation, deduplication, and active-budget downgrade rules as `submit_prompt`)
  - `output_schema` (optional `{ "name"?: string, "json_schema"?: object | string, "schema"?: object | string, "strict"?: bool }`, mapped natively across all four **Provider Adapters** with one automatic prompt-enforced JSON retry on upstream HTTP `400` rejection)
  - `max_tokens` (optional positive integer), `temperature` (optional number in `[0.0, 2.0]`), `timeout_ms` (optional positive integer; socket EOF, explicit cancellation, or timeout aborts via `CancelToken`)
  - `investigate` (optional `{ "cwd": string, "extra_read_roots"?: string[], "max_turns"?: int, "timeout_ms"?: int }`)
  - `daemon_generate_text` also accepts optional `offline: bool` (inheriting daemon startup offline mode when omitted).
- **Response `data` (`GenerateTextResponse`)**: `{ "text": string, "json"?: any, "provider"?: string, "model"?: string, "response_model"?: string, "usage"?: { "input": int, "output": int, "cache_read": int, "cache_write": int, "total_tokens": int }, "warnings"?: string[] }`. Mixed text+media single-shot requests retry once text-only if upstream rejects inline media (`HTTP 400`).
- **Error redaction**: Failures return a redacted `GenerateErrorWire` (`{ "code": string, "http_status"?: int, "message": string }`) under `response.data` on `daemon_generate_text` (with matching `error_code` and `error`) or `{"error": ...}` on `pike generate --json`, truncating multiline/HTML/JSON upstream error bodies and redacting echoed credentials (`sk-`, `Bearer `, `AIza`).
- **Read-only `investigate` mode**: When `investigate` is present, Pike runs an ephemeral `in_memory` **Session Channel** at `investigate.cwd` with `project_trust_override: false`, `mcp_mode: "disabled"`, `allow_interactions: false`, read-only tools `["read", "grep", "find", "ls"]`, and `ExecutionPolicy` preset `"read_only_investigate"` (`read_workspace: "allow"`, optional `extra_read_roots`, all other dispositions `"deny"`), bounded by `max_turns` (default `12`, clamped `1..64`) and `timeout_ms` (default `120000`, falling back from `investigate.timeout_ms` → `timeout_ms` → default). When `output_schema` is also requested, Pike extracts validated JSON directly or runs a final schema-enforced synthesis pass over the investigation notes.

## MCP Runtime, Exposure Modes, and Live Transport (`ADR-0005`)

- **Malformed `mcp.json`**: a session that `daemon_run` opens fails with `error_phase: "startup"`, like `pike -p`. A session opened by `daemon_open_session` or `daemon_attach` starts without the configured servers and reports a diagnostic.
- **Exposure modes**: `McpServerDefinition.exposure` (in `session_spec.explicit_mcp_servers`, `mcp.json`, `manage_mcp` with `action: "set_exposure"`, and `pike mcp add --exposure`) supports:
  - `"codemode"` is the default. Scripts can call these tools. The MCP host requests `codemode` activation when `auto_enable_codemode` is enabled.
  - `"deferred"` requests `tool_search` activation. Scripts can also use these tools.
  - `"direct"` declares selected tools directly.
  - `"hidden"` disables discovery and invocation.
- **Selection** accepts either names and `*` patterns or a sequence of exact `+name` and `-name` modifiers in `session_spec.tools`. An allowlist restricts helpers, too. Unless it is empty or includes an `mcp__` entry, indirect MCP tools remain available through permitted helpers. `exclude_tools` blocks registration, discovery and calls across routes.
- **Search** promotes matching indirect tools for the next request. Mode `only` keeps script-callable tools out of direct declarations while `codemode` is active. Explicitly selected `tool_call` remains available for integration testing.
- **History** stores `session_genesis` with structured `sections[]` (or opaque `content`), `frozen_tools`, `active_tools`, `promoted_tools`, `disabled_skills`, and `listed_skills`. Subsequent prefix changes commit at most one atomic `runtime_context_delta` per inference transition carrying structured `sections[]` (with `listed_skills` when it patches `skills`), `disabled_skills[]`, `introduced_skills[]`, and `tool_selection` (`added`, `removed`, `active`, `promoted`). The original `session_genesis` stays unchanged, and a tool-only delta contributes no `<system_reminder>` message.
- **Live server notifications**: `McpHost` handles `notifications/tools/list_changed` via debounced live `tools/list` refresh (re-registering updated server tools in **Tool Pipeline** and projecting updated `mcp_servers` via `mcp_state_updated` without mutating frozen **Session Genesis** declarations) and surfaces `notifications/message` entries as diagnostics.
- **Streamable HTTP GET SSE and OAuth**: Streamable HTTP **MCP Peers** open an optional persistent `GET` SSE stream (with `Last-Event-ID` reconnect backoff) for asynchronous server notifications and requests. OAuth-protected HTTP servers support RFC 9728 Protected Resource Metadata and RFC 8414 Authorization Server Metadata (with OIDC fallback) auto-discovery, RFC 7591 Dynamic Client Registration (when `client_id` is omitted), RFC 8252 loopback PKCE S256 login, and HTTP `403` `insufficient_scope` step-up re-authorization; non-OAuth host-injected HTTP servers continue to use bidirectional `host_request(mcp_auth_refresh)` on `401`/`403`.
- **CLI inspection**: `pike mcp list` probes live servers by default; pass `--offline` or `--no-connect` to inspect static configuration without opening connections.

## Command Execution (`bash`, `ADR-0011`)

- `bash` uses a synchronous contract: `{ "command": string, "timeout"?: number }`. There is no `background` parameter, no `bash_stop` tool, and no default timeout; an explicit positive `timeout` (in seconds) bounds execution before the process group is terminated (`SIGTERM` → grace → `SIGKILL`).
- Tool results carry bounded sanitized output (spilling overflow to disk) and body-free `BashDetailsWire` metadata (`execution_stop`, `exit_code`/`signal`, `wall_time_ms`, optional `timeout_ms`, and spill metadata).

## Branch Rollback, Snapshot Fork, Context Handoff, and Compaction (`ADR-0007`)

### Durable In-Place Branch Rollback (`switch_branch`)

- `switch_branch` accepts `record_id` (including explicit `null` or empty string for pre-genesis thread start) or `turn_id` (resolving to the last committed record of that **Prompt Run** on the active lineage) and optional branch-summary parameters.
- Appends a durable **Branch Head** record (`type: "branch_head"`, `target_id: "<record_id>" | null`) to the same **Session Locator** so rollback survives eviction and restart, and emits `branch_switched` with full branch-replayed state (`active_cursor`, `lineage`, `session_name`, `provider`, `model`, `thinking_level`, `compaction_count`).

### Snapshot-Safe Concurrent Fork (`daemon_fork_session` / `fork_session`)

- **Resident Daemon** control RPC `daemon_fork_session` (requiring `source_key` or `source_locator`) and attached **Host Protocol** command `fork_session` (defaulting to the attached session when source fields are omitted) accept optional `up_to_turn_id` or `up_to_entry_id` (mutually exclusive) and optional `target_cwd`.
- Reads the immutable committed prefix from the hosted session's in-memory **Conversation History** (hydrating deferred pre-compaction segments via read-only `pread` without blocking, mutating, or interrupting an active **Prompt Run**) or from disk when unhosted, atomically creates a new JSONL session with `parent_session` and `cwd = target_cwd` while preserving frozen **Session Genesis**, and returns `{ "session_id": string, "session_locator": string, "active_cursor": string | null }`.

### Atomic Context Handoff (`inject_history`)

- `inject_history` (`params`: `{ "handoff_id"?: string, "context"?: string, "messages": [{ "role": "user" | "assistant", "text": string }] }`) atomically appends a `context_handoff` **Conversation Record** and returns `{ "record_id": string, "deduplicated": bool, "active_cursor": string }`.
- Re-submitting an existing `handoff_id` on the active lineage succeeds as an idempotent no-op with `deduplicated: true`. **Context Compiler** expands `context_handoff` into ordered multi-turn messages after frozen **Session Genesis** without mutating the operator's first prompt.

### Unified Context Compaction (`compact_session` / `/compact`)

- `compact_session` (`params`: `{ "instructions"?: string }`) and built-in `/compact [instructions]` trigger manual **Context Compaction**; proactive threshold and reactive overflow compactions share the same unified patch stream:
  - `compaction_started`: `{ "kind": "compaction_started", "reason": "manual" | "threshold" | "overflow", "trigger": "manual" | "proactive" | "reactive", "compaction_attempt": int, "error_code"?: string }`
  - `compaction_completed`: `{ "kind": "compaction_completed", "status": "completed" | "noop" | "failed", "trigger": "manual" | "proactive" | "reactive", "before_tokens": int, "after_tokens": int, "summary": string, "compacted_record_count": int, "kept_record_count": int, "first_kept_record_id"?: string, "error"?: string }` (`kept_record_count` counts the records the new boundary kept, or for `noop` all records in the **Active Window**; boundaries are never counted)
- Manual compaction on an already-compact branch returns success with `status: "noop"` and emits `compaction_completed` (`status: "noop"`, `trigger: "manual"`).

### Work Outside a Prompt Run

The **Read Model** also says what a session does besides a **Prompt Run**, so an **External Host** can show it without tracking the commands it sent. The snapshot fields are present only while the work runs:

- `recovery.compaction_reason`: `"manual" | "threshold" | "overflow"`, the `reason` of the `compaction_started` in progress.
- `user_bash`: `{ "command": string, "exclude_from_context": bool }`, the running operator shell command. It starts with `user_bash_started` (`{ "kind": "user_bash_started", "request_id"?: string, "command": string, "exclude_from_context": bool }`) and ends with `user_bash_finished`; the field already goes with the `record_appended` of its `bash_execution` record.
- `summarizing_branch`: `true` while `switch_branch` with `generate_summary` summarizes the branch it leaves. It starts with `branch_summary_started` and always ends with `branch_summary_finished` (`{ "kind": "branch_summary_finished", "success": bool, "aborted": bool, "error_code"?: string, "error_message"?: string }`). If the branch was switched, `branch_switched` comes first; `success` is `false` even then if the summary could not be saved.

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
- `08_branch_rollback_and_restart_durability.jsonl`: durable in-place `switch_branch` rollback by `turn_id` (with full branch-replay `branch_switched`) and `null` pre-genesis rollback persisting across restart
- `09_concurrent_fork_and_context_handoff.jsonl`: `daemon_ping` + `daemon_attach` M2 capabilities, idempotent `inject_history` **Context Handoff**, and concurrent mid-run `daemon_fork_session` / `fork_session` with `up_to_turn_id` and `target_cwd`
- `10_compaction_and_full_history_hydration.jsonl`: `metadata_only` `daemon_attach`, manual `noop` and `completed` **Context Compaction** (`compact_session` and `/compact`), and on-demand full history hydration (`get_history`)

All golden fixtures are verified byte-for-byte against live `pike` output on every `./scripts/check.sh` run. Regenerate them directly from `pike` (or a caller-supplied `PIKE_BIN`) via `./scripts/update_host_golden.sh` (or `PIKE_UPDATE_GOLDEN=1`).
