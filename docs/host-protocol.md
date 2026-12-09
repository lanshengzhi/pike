# Pike Host Protocol

Pike exposes a single versioned, transport-agnostic, strictly `snake_case` NDJSON **Host Protocol** (`protocol_version: 1`) shared identically by:

- **Stdio**: `pike --mode host [OPTIONS]`
- **Resident Daemon (`AF_UNIX`)**: `daemon_attach` on a private Unix domain socket started via `pike daemon start --socket <path>`

Both transports share the unified `SessionSpec` **Wire Struct** (also used by `SessionChannel::Open` and CLI `--daemon`).

## Frame Envelopes

Every NDJSON line is a JSON object carrying `"type"`:

1. `request` (Host → Pike): `{"type":"request","id":"...","command":"...","params":{...}}`
2. `response` (Pike → Host): `{"type":"response","id":"...","command":"...","success":true,"data":{...}}` or `{"type":"response","id":"...","command":"...","success":false,"error_code":"...","error":"..."}`
3. `event` (Pike → Host):
   - `"event":"snapshot"`: initial `ReadModel` snapshot scoped by `history_projection` (`"full"` | `"active_window"` | `"metadata_only"`)
   - `"event":"patch"`: monotonically numbered `ReadModelPatch` delta (`revision = previous + 1`)
   - `"event":"interaction_cancelled"`: cancellation notification when an active `host_request` settles via policy change, interrupt, or disconnect
4. `host_request` (Pike → Host): bidirectional mid-run pause for `tool_approval`, `mcp_elicitation`, or `mcp_auth_refresh`
5. `host_response` (Host → Pike): reply correlated to a `host_request.id`

## Handshake and Capabilities

`initialize` (and `daemon_attach`) negotiates `pike_version`, `protocol_version: 1`, and honest `capabilities[]` feature flags. Incompatible major versions fail fast with `error_code: "protocol_error"`.

## Scoped History Projection

- `full`: full `ReadModel` records, lineage, and labels
- `active_window`: effective post-compaction active-branch window
- `metadata_only`: empty `records`/`lineage`/`labels` arrays alongside `record_count`, `retained_turn_ids`, `active_cursor`, `has_committed_genesis`, runtime/MCP/trust state, `pending_interactions`, active tools, and **Background Jobs**

## Golden Transcripts

Deterministic Milestone 1 **Host Protocol** transcripts live under `tests/fixtures/host_protocol/` (`01_handshake_and_turn_streaming.jsonl`, `02_approvals_and_elicitation.jsonl`, `03_steering_interrupt_and_resume.jsonl`, `04_mcp_auth_refresh.jsonl`) and are verified byte-for-byte against live `pike` output on every `./scripts/check.sh` run. Regenerate them directly from `pike` (or a caller-supplied `PIKE_BIN`) via `./scripts/update_host_golden.sh` (or `PIKE_UPDATE_GOLDEN=1`).
