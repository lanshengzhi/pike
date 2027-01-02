# Pike Host Protocol

An External Host controls one Pike session per connection. Both stdio and a Resident Daemon socket carry newline-delimited JSON (NDJSON) with `snake_case` protocol fields. Send one UTF-8 JSON object per line, flush each line and keep reading while a command is outstanding. Pike can ask for a decision before the command finishes.

## First exchange

Run this from the repository root after building `build/dev/pike`. It uses an isolated home and workspace, the mock provider and an in-memory session. It prints the protocol version, the assistant's text and the outcome of the Prompt Run.

```sh
python3 - <<'PY'
import json, os, subprocess, tempfile

args = [os.path.abspath('build/dev/pike'), '--mode', 'host', '--offline',
        '--no-session', '--no-tools', '--no-mcp', '--no-hooks']
with tempfile.TemporaryDirectory() as home, subprocess.Popen(
    args, cwd=home, env={'HOME': home, 'PATH': os.environ['PATH'], 'PIKE_PROVIDER': 'mock'},
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
) as p:
    def send(request_id, command, **params):
        frame = dict(type='request', id=request_id, command=command, params=params)
        print(json.dumps(frame), file=p.stdin, flush=True)

    send('1', 'initialize', protocol_version=1, history_projection='metadata_only')
    for line in p.stdout:
        frame = json.loads(line)
        if frame['type'] == 'response':
            if not frame['success']:
                raise RuntimeError(frame['error'])
            if frame['id'] == '1':
                print('Protocol', frame['data']['protocol_version'])
        elif frame.get('event') == 'snapshot':
            send('2', 'submit_prompt', prompt='Hello')
        elif frame.get('event') == 'patch':
            patch = frame['patch']
            if patch['kind'] == 'prompt_admitted':
                turn_id = patch['turn_id']
            elif patch['kind'] == 'assistant_text_delta':
                print(patch['text'], end='', flush=True)
            elif patch['kind'] == 'run_finished' and patch['turn_id'] == turn_id:
                print('\nOutcome', patch['outcome'])
                break
    else:
        raise RuntimeError('Pike closed the stream before run_finished')
PY
```

## Frames and errors

| Direction | `type` | Fields |
| --- | --- | --- |
| Client → Pike | `request` | `command` and optional string `id` and object `params` (defaults to `{}`). Use a distinct `id` for each outstanding request. |
| Pike → client | `response` | `command`, echoed `id` if available, boolean `success` and optional object `data`. On failure read `error_code` and `error`. |
| Pike → client | `event` | `event` is `snapshot`, `patch` or `interaction_cancelled`. Only snapshots and patches carry `revision`. |
| Pike → client | `host_request` | Pike's own string `id`, `kind` and object `payload`, with interaction details when applicable. |
| Client → Pike | `host_response` | Echo the `host_request.id` and send `ok` with `result` or `error`. See [Interactions](#interactions). |

Match responses by `id`. Events and replies can interleave. A successful request can admit work that later fails. For example, `submit_prompt` acknowledges submission, while `run_finished` reports the outcome. Keep stderr separate from stdout. Stdio startup can fail before any frame is written.

Send only documented fields. Pike rejects unknown fields in envelopes, command parameters and nested objects, including handoff messages, attachments and interaction results. Maps such as HTTP headers and environment variables accept caller-defined keys. A malformed envelope can produce a `parse` response without an `id`. Handle `protocol_error` for handshake errors, `invalid_argument` for unsupported commands or invalid parameters, `busy` for contention and `not_found` for missing targets. Inspect `error` for details. An idle-only command during active work can also return `invalid_argument`. Preserve unfamiliar error codes. Run errors have their own spelling, for example `Cancelled`.

End every frame with LF, including the last one. Pike accepts CRLF and skips empty lines. A complete frame with an error allows correction on the same connection. EOF with any bytes after the last LF closes the input without executing those bytes. Stdio reports the missing newline on stderr and exits `1`. An attached socket reports a `protocol_error` and closes.

For Gateway failures, use `error_code` for the category and `error` or `error_message` for the failed step and available HTTP status, recognized code and retry delay. These diagnostics follow the same [Gateway error rules](usage.md#gateway-errors) as the CLI and TUI.

## Initialization

**Stdio.** Start `pike --mode host` with the desired workspace, model, resources and persistence options. The process opens the session before reading input. Broken `mcp.json` content fails this startup with exit `2` before any frame is written (see [MCP](#mcp)). Send `initialize` first. Its `params` accept `protocol_version`, `history_projection` and optional `client_name` and `client_version` strings. Use `session_spec` only with the daemon's session commands. The first successful response is followed by a `snapshot` event.

**Daemon.** Connect a Unix stream socket to a private socket created by `pike daemon start --socket <path>`. Use a separate connection for each attachment and another for [daemon control](#daemon-control). Send a request like this on a fresh socket.

```json
{"type":"request","id":"a","command":"daemon_attach","params":{"protocol_version":1,"key":"editor-1","history_projection":"metadata_only","session_spec":{"session_mode":"in_memory","no_mcp":true,"execution_policy":{"preset":"approval_required"}}}}
```

A successful `daemon_attach` switches the connection to session commands and starts the event stream. Its `data` adds `key`, `session_id`, `session_locator`, `cwd`, `model`, `reused`, `history_projection` and optional `warnings` to the handshake fields below. With `defer_snapshot_until_initialize: true`, send `initialize` to start the stream and choose its projection. The daemon bridge for stdio uses this option.

### Capabilities

Send `protocol_version: 1`. A different version fails with `protocol_error` and the supported `min_protocol_version` and `max_protocol_version` in `data`. On success `initialize`, `daemon_attach`, `daemon_ping` and [probes](#probe) report `pike_version`, `protocol_version` and `capabilities`. Check feature names by membership and tolerate additions.

| Capability | Client behavior |
| --- | --- |
| `host_protocol_v1`, `scoped_history_projection` | Read the initial snapshot and follow [revisions](#snapshots-and-history). |
| `native_turn_id`, `active_steering`, `native_resume` | Correlate [Prompt Runs](#prompt-runs), send input during a run and resume from history. |
| `live_tool_call_delta`, `dual_scope_telemetry` | Display streaming calls and separate context occupancy from run totals. |
| `project_trust`, `execution_policy`, `tool_approval` | Control project resources and tool authorization and answer approvals. |
| `ephemeral_mcp`, `reconcile_mcp_servers`, `mcp_elicitation`, `mcp_auth_refresh` | Supply [MCP servers](#mcp), update connections and handle their questions. |
| `cache_policy` | Change [Session Settings](#session-settings) for caching. |
| `branch_rollback`, `fork_session`, `context_handoff` | [Switch branches, fork or inject history](#session-operations). |

### Session Spec

For `daemon_attach`, `daemon_run` and `daemon_open_session`, put session configuration in `params.session_spec`. Missing fields inherit daemon startup defaults. `params.history_projection` can override `session_spec.history_projection`. Use absolute paths on the daemon's machine. A nonempty `hooks_config_path` must be absolute, including when the client normally expands `~`.

- `cwd` selects the workspace, `config_dir` the profile and `session_dir` the storage directory. `session_mode` accepts `new`, `continue`, `open`, `fork`, `session_id` and `in_memory`. Use `session_arg` for a path or ID to open or fork, and `session_id` for an explicit session ID. `session_name` sets the display name.
- `model`, `provider`, `thinking`, `cache_retention`, `prompt_cache_scope` and `codemode` control initial selection. Explicit `model` and `thinking` override recorded choices on open. `host_instructions` contributes to Session Genesis. `host_system_suffix` accompanies the workspace outside that prefix.
- Review [authority](#execution-policy-and-project-trust) before admitting work. Set `allow_interactions` when the client can answer questions. `shell_env` provides a string map `env_overrides` and a `path_prepend` array for session shell commands. Treat requests containing credentials and tool output as sensitive.

A nonempty `params.key` allows reuse after detach. Only one client can hold the session at a time. Repeat the creation settings on reuse, including `cwd`, `shell_env`, `explicit_mcp_servers`, `disabled_skills`, `offline`, `allow_interactions` and tool and resource flags. Incompatible changes fail with `invalid_argument`. Reuse can change the model (with a provider hint), thinking, cache settings, `execution_policy`, `session_name` and `history_projection`. A key controls residency independently of persistence. Omitting it makes the resident session ephemeral. Use `in_memory` to avoid session file persistence.

See the [Session Spec fields](../include/pike/frontend/SessionSpec.hpp) and [value codecs and reuse rules](../src/frontend/SessionSpec.cpp) for the complete creation options.

## Snapshots and history

The initial `snapshot` event contains `revision`, `history_projection` and `snapshot`. Install it as a baseline. Each `patch` event has the next `revision` and a `patch` object identified by `kind`. Apply patches in order. If a revision is missing, request `get_snapshot`, replace the baseline and apply only patches newer than the returned revision. This also handles a query response that already includes the effect of a pending patch.

| `history_projection` | `records`, `lineage` and `labels` |
| --- | --- |
| `full` (default) | All currently loaded records, including other branches, the active lineage in order and the loaded labels. A deferred prefix can still be missing. |
| `active_window` | Records and IDs from the active branch. After compaction the latest boundary comes first, followed by the retained records and subsequent history. Labels still cover the loaded history. |
| `metadata_only` | `records`, `lineage` and `labels` are empty. `retained_turn_ids` still lists the Turn IDs on the active branch. Live state, queue, pending interactions, resources, tools and telemetry remain available. |

`record_count` counts loaded records before filtering. Every snapshot lists distinct `retained_turn_ids` in order of first appearance on the active branch, including Turn IDs from deferred records. Check `active_cursor`, `has_committed_genesis`, `has_deferred_prefix` and `unsupported_record_count` separately. Use `lineage` to select records by `id` when displaying the active branch. A record can include `parent_id`, `timestamp` and `turn_id` alongside its type-specific fields. Labels carry `target_id`, `label` and optional `timestamp`.

- `get_snapshot` returns `data.revision`, `data.history_projection` and `data.snapshot`. Omitting `history_projection` reuses the initial scope. Explicit `history_projection: "full"` loads any deferred prefix. `ensure_full_history: true` requests the same loading even for a narrower result.
- `get_history` loads any deferred prefix and returns the same shape with `history_projection: "full"` and `has_deferred_prefix: false`. Neither query changes the default scope.
- `has_turn_on_active_branch` takes `turn_id` and returns `turn_id` and `present`. It uses the retained IDs without loading deferred records. Presence means a committed record exists on that lineage, even if the run failed.

Projection controls snapshot size only. Patches can include full records even after `metadata_only`. On `session_history_hydrated`, replace the history arrays and cursor and clear the deferred flag. On `session_replaced`, install the new identity, history, `retained_turn_ids` and branch state. A client that cannot apply a patch can fetch another snapshot. See the [Read Model](../include/pike/session/ReadModel.hpp), [patch application](../src/session/ReadModel.cpp) and [record codec](../src/session/SessionCodec.cpp).

## Prompt Runs

Send `submit_prompt` with a `prompt` string, optional [attachments](#attachments) and `invoked_skills` names. For example, `{"type":"request","id":"p","command":"submit_prompt","params":{"prompt":"Explain this workspace","reject_if_busy":true}}` requests a fresh run. `reject_if_busy: true` rejects active work or an existing queue with `busy`.

Pike prepares attachments before admitting a prompt. A slow file can delay its reply and later prompt replies. Queries and `interrupt_run` can finish meanwhile. `reject_if_busy` also checks pending submissions. An interrupt or `clear_queued_prompts` returns `cancelled` for each submission still awaiting admission. These requests have no Turn ID yet. The Prompt Queue rules below apply after admission.

The response's `data.queued` reflects whether a Prompt Run was active at admission. A new `turn_id` can be absent from the response, including when a run finishes immediately. Use `prompt_admitted.turn_id` to track the run. Several model calls and tool batches can share that ID. Built-in [slash commands](#skills-and-slash-commands) can complete without starting a run.

### Streaming and completion

- Append `assistant_text_delta.text` and `assistant_reasoning_delta.text` to the current assistant output. For `assistant_tool_call_delta`, group by `index` within the current response, retain `id` and `name` when present and concatenate `arguments_delta`. Fragments can be incomplete JSON.
- `tool_started.tool` identifies an execution by `tool_call_id`. Use that ID for `tool_output_delta` (`stream` and `text`), `tool_progress_updated` (`progress_json`), `tool_phase_changed` (`running`) and `tool_completed`. Snapshots expose `streaming_text`, `streaming_reasoning`, `streaming_tool_calls` and `active_tools` for work in progress.
- `record_appended` and `tool_completed` each carry a committed `record`, `record_id`, `parent_id`, `timestamp` and optional `turn_id`. Committed `tool_result` records include a typed `effect` (`not_started`, `definitely_no_effect`, `took_effect` or `unknown`) set from execution state rather than result text. Use the record for history so streamed fragments do not appear twice. For a failed Codemode script, `content` carries the error diagnostic bounded to 4 KiB UTF-8 (including the cut notice when text is omitted) and `error_message` a message summary bounded to 1 KiB UTF-8 (also carrying the cut notice when that summary is cut) per the internal [script error limit](tools.md#run-a-script-or-a-hook); `effect` still reflects execution state. `hook_started` and `hook_completed` identify Lifecycle Hooks by `hook_run_id` and report `event`, `name`, `source`, `status`, `duration_ms` and `entries`.
- `run_finished` ends one `turn_id`. Read `outcome` (`completed`, `aborted`, `truncated` or `error`), optional `error_code` and `error_message`, and `prompt_dropped`. A dropped prompt did not reach its history record. `finish_reason` (`stop`, `length`, `tool_calls` or `content_filter`) describes model termination and can be `stop` even on interruption. A reply ending at the output limit reports `truncated` with `finish_reason` set to `length`. Pike records partial content and usage, skips tool execution and holds queued input.

`status` can be `idle`, `running` or `closed`. Snapshots include `active_turn_id`, `last_turn_id`, `last_outcome` and `last_prompt_dropped`. `turn_settled` means no run is active and `queued_prompts` is empty. Check `pending_interactions` and other work independently, including `user_bash`, `summarizing_branch` and `recovery`.

### Queue, interruption and recovery

`submit_prompt` accepts `delivery` of `steer` (default) or `follow_up`. Use `steer_prompt` or `follow_up_prompt` for the corresponding delivery while a run is active. When idle, either can start a run. Steering waits for the current assistant response and its tools. Follow-up enters the same run when no tool work or steering remains. `set_queue_mode` accepts `steering_mode` and `follow_up_mode`, each `one_at_a_time` or `all`.

`queued_prompts_changed.prompts` replaces the entire queue. Entries include `id`, `delivery`, `text`, `attachment_count` and optional `invoked_skills`. Other work such as manual compaction can queue input even when `data.queued` is false. Follow the queue patches.

- `interrupt_run` requests cancellation. It can also stop user shell work, compaction, branch summaries and pending interactions. Wait for the active run's `run_finished` after `interrupt_requested`. Cancellation cannot undo an external effect. Workspace file writes use atomic replacement as the cancellation boundary (see [workspace file replacement](tools.md#workspace-file-replacement-and-cancellation)): `tool_completed` for a `write` or `edit` call reports `effect` `definitely_no_effect` when cancellation stopped it before publication, `took_effect` when replacement completed despite the interrupt, and `unknown` (not `error_code` `Cancelled`) if the filesystem did not settle within the bounded wait. `run_finished` still reports `outcome` `aborted` in all three cases.
- By default an interruption or failed run can leave uninjected input pending. Held Input does not start a run by itself. A new ordinary prompt releases Held Input in order; `resume_run` never sends Held Input. Use `clear_queued_prompts` to discard queued entries or pass `clear_user_queue: true` to `interrupt_run`. Clearing also discards queued input awaiting a `user_prompt_submit` Lifecycle Hook (without aborting the active run on `clear_queued_prompts`). `switch_branch`, `switch_model` (except re-selecting the active model), and `cycle_model` fail with `Busy` while queued prompts are pending. Keep a client copy of anything needed after disconnect.
- `resume_run` starts a fresh `turn_id` from the active branch without appending a blank prompt and without sending Held Input. It requires unfinished work on the active branch (an unanswered prompt, custom message, completed tool results awaiting a response, unresolved tool calls, blocked stop-hook context, or an aborted/failed attempt with work left) and rejects empty branches, Session Genesis or configuration alone, external context alone, normal completed answers, and length-truncated answers. Check committed history and any external effects before repeating a request whose result was lost.
- During automatic retry, `recovery_retry_scheduled` reports `attempt`, `budget`, `delay_ms`, `remaining_ms` and `error_code`. `recovery_retry_countdown` updates the delay and `recovery_retry_started` reports the attempt. Use `abort_retry` to stop retrying. The snapshot's `recovery.phase` is `idle`, `retry_scheduled` or `compacting`.

### Usage

`turn_telemetry_updated` and `get_session_stats` can supply `context_occupancy` for the latest applicable call and `turn_telemetry.billed_usage` aggregated for `turn_id`. Use `used_tokens`, optional `max_tokens` and `auto_compact_threshold` for context capacity. Use `input_tokens`, `output_tokens`, `cache_read_tokens`, `cache_write_tokens` and `total_tokens` for run totals. Optional `cache_write_1h_tokens` is part of cache writes. Check `has_known_cost` and `cost_source` before displaying `total_cost_usd`. `get_session_stats` also returns `data.stats` for the session and can load deferred history.

## Interactions

Keep servicing `host_request` even while idle. A Tool Approval or MCP elicitation appears first in `snapshot.pending_interactions` or `interaction_opened.interaction`. Use `interaction_id` to match the same question in the Read Model and `active_tools[].awaiting_interaction_id`. Use **`host_request.id`** for the reply, even when `turn_id` or `tool_call_id` is present.

For example, if Pike asks for Tool Approval with `id: "hr_1"`, a client can decline and supply feedback.

```json
{"type":"host_response","id":"hr_1","ok":true,"result":{"decision":"decline","feedback":"Show me the proposed edit first."}}
```

| `kind` | `payload` and reply `result` |
| --- | --- |
| `tool_approval` | Show `tool_name`, `arguments_json`, `category`, `target_paths`, `outside_root_paths` and any `command`, `mcp_server`, `reason` or `parent_tool_call_id`. Send `decision` of `accept`, `accept_for_session`, `decline` or `cancel`. `accept_for_session` uses `proposed_session_grants` unless a nonempty `session_grants` array is supplied. `decline` can include `feedback` and lets the run continue. `cancel` interrupts it. |
| `mcp_elicitation` | Display `server_name`, `message` and the form described by `requested_schema_json`. Send `action` of `accept`, `decline` or `cancel`. For acceptance provide `content` as an object or `content_json` as a JSON string. Include every required field and only declared fields, using the requested types, choices and ranges. Send `{}` for a yes/no question. Pike returns `invalid_argument` for an invalid answer and keeps the question open for correction. Pike rejects URL mode with `-32602`. |
| `mcp_auth_refresh` | For an injected HTTP server without OAuth, `server_name` and `http_status` identify a 401 or 403. Send `refreshed: true` and a string map `headers` to replace the credentials, or `refreshed: false` with optional `error_message`. This exchange uses just the request ID and can lead to `auth_required`. |

A reply with `ok: false` and `error` declines approval, cancels elicitation or fails refresh. A valid `host_response` gets no success response. Watch `interaction_resolved` for approvals and forms. Alternatively, `resolve_interaction` accepts `interaction_id`, `kind` and the corresponding result fields directly in `params`. Answer each question once.

Dismiss a withdrawn question on `interaction_cancelled`, using `request_id`, `kind`, `reason` and optional `interaction_id`. Discard late answers. For credential refresh, check that the connection still belongs to the intended server before sending new headers. An MCP form can outlive `run_finished`. While it is open, requests to that server and a `codemode` script waiting on them do not time out.

## Execution Policy and Project Trust

The Host connection is privileged. Use a private channel and control which callers can send commands. Project Trust governs loading workspace resources. Execution Policy governs tool calls. Neither provides OS isolation for arbitrary shell commands.

- Inspect `resources.project_trust_state`, `project_trusted`, `has_trust_requiring_resources` and `detected_local_resources`. Headless startup skips trust-requiring resources in an undecided workspace. `session_spec.project_trust_override` is a boolean override. `set_project_trust` accepts `action` of `trust`, `trust_parent`, `untrust`, `clear`, `trust_session_only` or `untrust_session_only`. The last two apply only to this session.
- Local stdio starts with `full_access`. A daemon client can set `session_spec.execution_policy` at creation. The launch policy bounds later replacements, including on reattach. A client can narrow permissions and restore them within that limit. Startup tool exclusions still apply.
- Send `set_execution_policy` with a complete `policy` object. For example, `{"policy":{"preset":"approval_required"}}` requires approval for workspace edits. Choose `full_access`, `approval_required` or `auto_accept_edits` and optionally tighten its dispositions, or omit `preset` and specify all eight categories. Each takes `allow`, `ask` or `deny`.

  ```json
  {"policy":{"read_workspace":"allow","read_outside_workspace":"ask","edit_workspace":"deny","edit_outside_workspace":"deny","bash":"deny","mcp_read_only":"ask","mcp_mutating":"deny","other_dynamic":"deny"}}
  ```

- A successful replacement clears Session Grants and re-evaluates pending Tool Approvals. The response and `execution_policy_changed` carry `policy`. An invalid or incomplete replacement returns `invalid_argument` and preserves the current policy, grants and pending approvals. Examples include `{}`, an empty preset, a partial category map, a duplicate key and an empty rule.
- `extra_roots` extends workspace classification for reads and writes. `extra_read_roots` extends it only for reads. Supply existing directories. Pike resolves relative paths against the Session working directory. `tool_rules` maps names to dispositions. `mcp_server_rules` maps server names to `read_only`, `mutating` and `tool_rules` restrictions. Direct operations, targets of `tool_call` and nested `codemode` operations go through the same gate. `read_many` also checks `read`, and `edit_many` checks `edit` for `edits` and `write` for `content`. The strictest applicable rule wins across the batch.
- An `ask` requiring a decision fails closed without an interaction handler. User or explicit hooks can approve a policy `ask`. Project hooks can only tighten policy.

### Shell commands

The model's `bash` tool takes `command` and an optional positive `timeout` in seconds. It runs synchronously without a default timeout. Results carry bounded output with `execution_stop`, elapsed time and optional timeout and [spill details](tools.md#output-spill). A signal sets `execution_stop` to `signaled` and supplies `signal` and `signal_name`. A lost exit status sets `execution_stop` to `unknown`. Both omit `exit_code`. When output may be incomplete, the details include `incomplete_output: true`.

For a shell command requested by the operator, `run_user_bash` takes `command`, optional `timeout_ms` and `exclude_from_context` (default `false`). Track `user_bash_started`, `user_bash_output_delta` and `user_bash_finished` by their `request_id`. The snapshot's `user_bash` clears when the `bash_execution` record arrives. The delayed response reports `command`, `output`, `success`, `cancelled` and `truncated` in `data`. An ordinary exit includes `exit_code`. Signal termination includes `signal` instead. A lost status sets `execution_stop` to `unknown` and omits both fields. Timeouts and startup failures use `timed_out` and `spawn_failed`. `truncated` flags the capture limit. `incomplete_output: true` warns that a pipe stayed open or the interruption settled early. Check `data.success` separately from response success. A persistence failure can return `io_error` after execution. Use `abort_user_bash` to stop the command.

## MCP

Pike can retry connection setup after credential renewal. An MCP tool call that encounters HTTP 401, 403 or 404 can already have taken effect. Pike reports that the call **may have arrived** and requires a new authorized call. After a session expires, Pike initializes a new session and checks its tool catalog before accepting later calls. On those HTTP errors, interruption or timeout, Pike sends a best-effort `notifications/cancelled` for an abandoned call using its original request ID. The service may still finish the operation.

`session_spec.mcp_mode` selects `discover_config`, `explicit_only` or `disabled`. Under discovery, `explicit_mcp_servers` overlays user and trusted project definitions by name. Explicit servers can run independently of project trust. For stdio `pike --mode host`, loaded `mcp.json` startup failures follow [MCP configuration](configuration.md#mcp-configuration) before the Host endpoint opens and before any protocol frame is written. Malformed `mcp.json` during `daemon_run` startup fails with `error_phase: "startup"`. `daemon_open_session` and `daemon_attach` can instead start without configured servers and report diagnostics.

Each explicit server requires `name`. Use `transport: "http"` (default) with `url` and optional `headers`, or `transport: "stdio"` with nonempty `argv` and optional `env` and `cwd`. `headers` and `env` are string maps. Other options include `enabled`, `description`, `initialize_timeout_ms`, `request_timeout_ms`, `exposure` and per-tool `tool_exposure`. Server status omits connection credentials.

- `codemode` exposure defaults to script access. `deferred` requests discovery through `tool_search` and also permits script access. Search can promote tools for a later request. `direct` declares selected tools, and `hidden` prevents discovery and calls. `session_spec.tools` selects names and `*` patterns or exact `+name` and `-name` modifiers. `exclude_tools` blocks tools across routes. Selection alone grants no approval.
- `reconcile_mcp_servers` accepts `operations`, an array of `{"op":"upsert","server":...}`, `{"op":"remove","server_name":"..."}` or `{"op":"reconnect","server_name":"..."}`. Upserts use the explicit server shape. `manage_mcp` takes `action` (`status`, `reconnect`, `enable`, `disable`, `set_exposure` or `logout`), `server` and, for `set_exposure`, `exposure`.
- Follow `mcp_state_updated.servers` to update `mcp_servers`. Each entry includes `name`, `scope`, `transport`, `exposure`, `status` (`connecting`, `ready`, `disabled`, `error` or `auth_required`), `tool_count` and `tool_names`. Surface optional `error_message` and `authorization_url` to the operator. Live server notifications can change tools or add diagnostics. Handle [authentication refresh and forms](#interactions) independently of prompt completion.

## Skills and slash commands

`resources.skills` and the workspace probe's `skills` expose `name`, `description`, `file_path`, `scope` (`user`, `project` or `explicit`), `disable_model_invocation`, `user_invocable` and optional `display_name` and `short_description`. Send explicit skill names in `invoked_skills`. The prompt record preserves raw `text` and can include `invoked_skills`, `template_name` and `expanded_text`.

Set `session_spec.disabled_skills` initially. `set_disabled_skills` takes and returns `disabled_skills` as an array of names and publishes `resources_reloaded`. Pike rejects disabled skills in later invocations. Changes to skill visibility, prompt sections and tool declarations can appear in a `runtime_context_delta` at a subsequent inference. The original `session_genesis` stays unchanged.

`get_commands` returns `data.commands`. The same registry appears in `resources.slash_commands` and workspace probes. Entries carry `name`, `description`, `source` (`builtin` or `template`) and optional `input_hint`, `scope` and `file_path`. Send `/compact [instructions]`, `/trust` or `/reload` as plain prompts without attachments or invoked skills. Built-ins take precedence over templates. Check `resources.diagnostics` for collisions.

## Session Settings

Read effective settings from the snapshot. `session_settings_changed` carries only changed fields in one patch. `branch_switched` and `session_replaced` carry the model and thinking level they restore. `resources_reloaded` reports resource changes. Use `reload_resources` to reread files. The response reports validation of the candidate. Invalid Hook configuration returns an error and retains the previous authorized checks. A successful publication produces `resources_reloaded`.

Once history exists, Pike saves a model or thinking change before publishing it. If the save fails and rollback succeeds, the next prompt uses the previous settings. If the append outcome is uncertain, Pike returns `io_error` and blocks further commands except cancellation, queue clearing, export and close. Inspect the snapshot or export the committed records, then close and reopen the session.

- `get_available_models` returns `models` with `key`, `id`, `provider`, `name`, `context_window`, `max_output_tokens`, `supports_reasoning` and `reasoning_levels`, plus `active_provider` and `active_model`. When idle, use `switch_model` with `model` or `cycle_model` with optional `backward`.
- `get_available_thinking_levels` returns `levels` and `active_thinking_level`. Use `set_thinking_level` with `level` or `cycle_thinking_level`. Pike clamps `thinking_level` to the active model. A `thinking_level_change` record can preserve a different `requested_level` for a later model.
- `set_cache_policy` accepts `cache_retention` (`short`, `long`, `none`), `prompt_cache_scope` (`prefix`, `session`, `off`) and `clear_prompt_cache_scope`. `set_auto_retry` and `set_auto_compaction` each take a boolean `enabled` and report `auto_retry_enabled` or `auto_compaction_enabled`.

Retry, compaction, cache and [queue](#queue-interruption-and-recovery) overrides survive reload and take precedence over `config.json` for the session. They do not write that file or become history. Replacing the session resolves them again. Taking a snapshot fork leaves the source settings intact.

## Session operations

When idle, `new_session` (optional `session_id`, `parent_session`, `name`), `resume_session` (`session_path_or_id`), `clone_session` (copy the tree and cursor) and `import_session` (`input_path`) replace the attached session. Each returns `session_id` and `session_locator`. Opening a session does not start a Prompt Run.

`export_session` writes the entire session tree as JSONL. Omit `output_path` or pass an empty string to use `pike-session-<session-id>.jsonl` in the session workspace. An explicit path can have any suffix. The response returns `output_path` and the `session_exported` patch includes that path and `format` set to `jsonl`.

Use `set_session_name` with `name` to rename the whole session. The latest rename applies to every branch, including the root. Use `set_entry_label` with `target_id` and `label` to label a record. Send a null `label` to remove it.

### Switch branches

`switch_branch` accepts `record_id` or `turn_id`. The latter selects the last committed record of that run on the active lineage. Send `record_id: null` or an empty string for the position before Session Genesis. Pike records the Branch Head in the same session. Switching leaves other branches and workspace files in place.

`branch_switched` reports `active_cursor`, `lineage`, the current `session_name` and restored branch settings including `provider`, `model`, `thinking_level` and `compaction_count`. Supply `summary` or request `generate_summary: true` with optional `summary_instructions`. Generation can outlast the response. Track `branch_summary_started` and `branch_summary_finished` (`success`, `aborted` and optional `error_code` and `error_message`). Pike saves the Branch Head and summary together before switching. A failed save leaves the previous branch active. When a generated summary reports usage and its save fails, `branch_summary_finished` carries `provider`, `model` and `usage`. The live session totals include that usage until the session closes or is replaced.

### Fork a session

**`fork_session` keeps the current session attached.** By default it copies committed ancestry from that session into a new session, even during an active run. The run continues and the fork leaves the source cursor unchanged. Use the returned locator in a separate connection or explicitly `resume_session` when ready to switch.

- Omit the source to fork the attached session. `source_locator` selects a persisted session. `source_key` selects a session in the daemon. The separate `daemon_fork_session` control request requires a source.
- Omit the cut to use the active cursor. `up_to_turn_id` selects the last committed record for that run on the active lineage. `up_to_entry_id` selects a specific entry. Supply at most one. A mid-run cut excludes later commits and streaming fragments.
- `target_cwd` sets the copy's workspace. The response contains the new `session_id`, `session_locator` and `active_cursor` (a string or null). The copy retains the selected Session Genesis and records its parent for a persisted source.

### Context handoff

When idle, `inject_history` appends one `context_handoff` record. Supply `context` text, `messages` or both. Each message carries `role` (`user` or `assistant`) and `text`. The Context Compiler presents the messages in order without editing the operator's first prompt. The response contains `record_id`, `deduplicated` and `active_cursor`. Retrying with the same nonempty `handoff_id` on the active lineage returns the existing record with `deduplicated: true`.

### Compaction

`compact_session` accepts optional `instructions` and waits for completion. The `/compact` prompt and automatic compaction share the patch stream. `compaction_started` reports `reason` (`manual`, `threshold`, `overflow`), the corresponding `trigger` (`manual`, `proactive`, `reactive`), `compaction_attempt` and optional `error_code`. The snapshot exposes `recovery.compaction_reason` while active.

The `overflow` trigger requires the provider's structured error code `context_length_exceeded` and enabled automatic compaction. Pike retains the current task and unanswered inputs when choosing a cut. Without a safe cut, `compaction_completed` reports `failed` and the reason. Pike sends no summary request or retry.

`compaction_completed` reports `status` (`completed`, `noop`, `failed`), `trigger`, `before_tokens`, `after_tokens`, `summary`, `compacted_record_count`, `kept_record_count` and optional `first_kept_record_id` and `error`. `noop` succeeds and counts all Active Window records except boundaries as kept. `compaction_finished` includes `success`, `aborted`, `will_retry` and any reported usage.

## Shutdown

Use `close_session` when idle to close the session and receive `session_closed`. End the transport separately. Keep stdin open until desired results arrive, then close it and drain stdout. Stdio EOF and attached socket disconnect request interruption, clear queued user input and cancel pending questions. A broken connection can prevent delivery of the final events.

To keep a keyed session available, detach by closing the connection after work settles. Detached, settled sessions can expire or be evicted. Keep the locator for a persisted session. Use a control connection to retire a key or stop the daemon.

## Daemon control

Use the same `request` envelope on a socket before attachment. The daemon limits incoming control lines to 16 MiB, including encoded attachments. Use local paths for larger inputs.

- `daemon_ping` reports version, capabilities and daemon statistics. `daemon_list_sessions` returns `sessions` with keys, locators, attachment state and `turn_settled`.
- `daemon_open_session` requires `key` and accepts a [Session Spec](#session-spec) without attaching. `daemon_close_session` takes `key` and refuses an active attachment or run unless `force: true` disconnects or aborts it. `daemon_shutdown` stops the daemon.
- `daemon_run` submits `prompt` or an ordered `prompts` array with optional `key` and `session_spec`. Only the first prompt receives `attachments`. Set `literal_first_prompt: true` to treat built-in Session Commands in the first prompt as text, as Print does for piped input. Use `allow_interactions: false` inside the spec for unattended work. `stream_events: true` sends any `daemon_warning` frames, a snapshot and patches before the final response. Check `data.status` (`completed`, `aborted`, `truncated`, `error`) even when `success` is true. The result includes `key`, `session_id`, `finish_reason`, `turns`, `text`, `usage` and any run errors. A batch stops on a non-completed run.

## Attachments

Session prompts, `daemon_run` and [Generate](#generate-text) share `attachments`, an array of objects. Each takes exactly one nonempty `path` (local regular file) or `data` (Base64 or a Base64 data URL), with optional `mime_type` and `filename`. Use absolute paths. Session-relative paths resolve under the session workspace, while direct generation reads from the process directory.

Pike checks the bytes for PNG (excluding APNG), JPEG (excluding JPEG-LS), GIF, WebP or PDF. The limits are 100 inputs per submission, 10 MiB per image, 20 MiB per PDF and 80 MiB of images total. Pike skips duplicate content by SHA-256 within a submission. See the [media fields and limits](../include/pike/support/MediaBlobStore.hpp).

Session prompt records carry references with `sha256`, `mime_type`, `byte_size` and optional `filename` and `page_count`. The Media Blob Store keeps the bytes separately. In-memory sessions keep the bytes in memory. Pike verifies the stored bytes against `sha256` before replay. Missing or mismatched historical media becomes a text placeholder and produces a `media` diagnostic. Known unsupported modalities can reject a media-only prompt with `invalid_argument`. Mixed prompts keep a text reference and report a `media` diagnostic. Unknown modality support allows submission. Replay can substitute text after a model switch. The inline budget is 100 PDF pages and 24 MiB of Base64 data. Excess media, PDFs with unknown page counts and PDFs on `openai_chat_completions` can fall back to text references.

## Generate text

For unstructured generation, a reply cut off at the output limit returns partial `text`, any reported `usage` and `outcome` set to `truncated`. Requests with `output_schema` return an error for an incomplete reply. The standalone command exits with status 1 in both cases.

`daemon_generate_text` takes the shared [Generate request](../include/pike/cli/GenerateCommand.hpp) in `params` and returns the result in `data`. The standalone JSON interface uses the request and result objects directly. See [CLI usage](usage.md#generate-one-result) for invocation. Only the daemon request accepts an additional `offline` boolean, which defaults to the daemon's startup setting. It controls catalog access. Generation can still contact a provider.

| Field | Meaning |
| --- | --- |
| `prompt`, `attachments` | Supply nonblank text or a nonempty [attachment array](#attachments). |
| `model`, `thinking`, `system_prompt` | Optional strings. Omit `model` or use `default` for the default selection. Thinking defaults to `off` and is clamped to the model. |
| `max_tokens`, `temperature`, `timeout_ms` | Optional positive token limit, number from 0 through 2 and unsigned timeout in milliseconds. Zero disables the timer. Disconnecting cancels a pending daemon call. |
| `output_schema` | Supply `json_schema` (alias `schema`) as an object or a string encoding an object. Optional `name` defaults to `response` and `strict` to `true`. |
| `investigate` | Requires `cwd`. Optional `extra_read_roots`, `max_turns` (default 12, clamped to 1–64) and `timeout_ms` (overrides the outer timeout, default 120000). |

Direct generation uses no session. On an upstream HTTP 400 bad request Pike can currently retry once without inline media for a mixed prompt and once with schema instructions in the prompt in place of native schema forwarding. `investigate` uses a temporary in-memory session with `read`, `grep`, `find` and `ls`, project trust disabled, and no MCP, hooks or interactions. It can make a final synthesis request for structured output.

The result contains `text` and may include `provider`, `model`, `response_model`, `usage` (`input`, `output`, `cache_read`, `cache_write`, `total_tokens`), `warnings` and `json`. `json` is omitted unless `output_schema` is requested. With `output_schema`, success requires normal completion and `text` containing exactly one complete JSON value of any JSON type (object, array, string, number, boolean or `null`) surrounded only by JSON whitespace (space, tab, LF, CR). Direct generation never extracts from markdown fences or surrounding prose, repairs malformed text, selects one of several values, or starts an extra repair inference for a non-conforming reply; an upstream HTTP 400 fallback reply or final `investigate` synthesis reply is held to the same syntax and completion rules. `text` is unchanged and `json` holds the parsed value, including an explicit JSON `null` (`"json":null` present, not omitted).

Pike checks JSON syntax, not schema conformance: `{}` or `null` against an object schema with required fields still succeeds at Pike's boundary, and **the caller must validate `json` against the caller's schema before using it**. Incomplete or abnormal completion — length truncation even with parseable text, refusal or content filtering, tool-only replies, empty text, or a missing finish reason — fails rather than returning success. A structured JSON syntax failure reports `code` `parse_error`; completion failures report `code` `protocol_error`. Generation errors carry `code`, `message` and optional `http_status` in `data` alongside the daemon's `error_code` and `error` (with `success` `false`), while `pike generate --json` exits `1` and wraps the same redacted error object in `error`.

## Probe

`daemon_probe` accepts optional `cwd`, `refresh`, `offline` and `project_trust_override`. The CLI JSON probe emits the same [probe result](../include/pike/cli/ProbeCommand.hpp) directly. The daemon wraps it in `data`, allows the trust override and inherits its startup offline setting when omitted. Both expose versions, capabilities, `providers`, `models`, selection defaults and `diagnostics`. Inspect provider `ready` flags and model `provenance`. A `credential_store_permissions` warning means stored keys were ignored because of file permissions.

Without `cwd`, the global probe skips workspace resources. With `cwd`, it adds `workspace`. `daemon_workspace_snapshot` requires `cwd` and returns the workspace object directly in `data`. Inspect `project_trust`, `project_config_loaded`, [skills and slash commands](#skills-and-slash-commands) and diagnostics. `workspace_models` appears only if trusted project configuration changes the catalog.

Probes reread local settings and credentials. `offline: true` suppresses catalog network calls, including refresh. Otherwise cached or declared models usually suffice. A ready route without either can trigger a cold probe bounded to 1.5 seconds. `refresh: true` requests conditional model discovery and updates the catalog cache.

## Verification

The [Host client](../tests/cli/HostClient.hpp), [stdio tests](../tests/cli/HostProtocolE2ETest.cpp) and [daemon tests](../tests/cli/DaemonHostTest.cpp) show live exchanges and assert their effects. The [version and capabilities](../include/pike/cli/HostProtocol.hpp), [protocol codecs](../src/cli/HostProtocol.cpp) and [daemon handlers](../src/cli/DaemonCommand.cpp) define the frames.

[Golden tests](../tests/cli/HostProtocolGoldenTest.cpp) define the scenarios and ordering. They normalize selected variable values such as generated IDs, paths, timestamps and loopback ports, then compare the serialized records byte for byte with [expected transcripts and probe fixtures](../tests/fixtures/host_protocol/). Transcript lines wrap a frame in `dir` (`c2s` or `s2c`) and `frame` for the test only.

Run the relevant checks from the repository root. A filtered test run checks only matching cases.

```sh
./scripts/check.sh 'Host Protocol E2E:*'
./scripts/check.sh 'Resident Daemon Host Protocol:*'
./scripts/check.sh 'Host Protocol Golden:*'
```

For an intentional change to expected behavior, regenerate with [`./scripts/update_host_golden.sh`](../scripts/update_host_golden.sh). Review the reason and the full fixture diff. These files are protected acceptance expectations and require maintainer review.
