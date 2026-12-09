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

## Offline-First JSON Probe and Workspace Snapshot

Pike exposes one unified, trust-free, offline-first `snake_case` **Wire Struct** probe contract across CLI and **Resident Daemon** control RPCs (`ADR-0008`):

- **CLI**: `pike probe --json [--refresh] [--offline] [--cwd <dir>]`
- **Daemon global probe**: `daemon_probe` (`params`: `{ "refresh"?: bool, "offline"?: bool, "cwd"?: string, "project_trust_override"?: bool }`) — returns the identical `ProbeResultWire` payload under `response.data` and reloads `config.json`, **Provider Credential Store** (`provider-credentials.json`), local catalog cache, and `trust.json` live without restarting the daemon.
- **Daemon workspace snapshot**: `daemon_workspace_snapshot` (`params`: `{ "cwd": string, "refresh"?: bool, "offline"?: bool, "project_trust_override"?: bool }`) — evaluates **Project Trust** non-interactively (`has_ui: false`), lists undecided `.pike/` resources without auto-trusting, returns workspace `skills` and `slash_commands`, and populates `workspace_models` only when a trusted `<cwd>/.pike/config.json` alters the effective catalog.

Default probes run strictly workspace-free (when `cwd` is omitted) with zero network I/O whenever ready providers already have cached or declared models (bounding cold probes for uncached, undeclared ready routes to 1.5 s). Explicit `--refresh` / `refresh: true` performs conditional ETag `If-None-Match` `GET /models` discovery and atomically updates `<state_dir>/model-catalog-cache.json`. Non-`0600` credential store files fail closed on stored keys and emit a structured `credential_store_permissions` warning diagnostic with the `chmod 600` remediation command.

## Golden Transcripts and Probe Fixtures

Deterministic Milestone 1 **Host Protocol** transcripts and probe fixtures live under `tests/fixtures/host_protocol/`:

- `01_handshake_and_turn_streaming.jsonl`
- `02_approvals_and_elicitation.jsonl`
- `03_steering_interrupt_and_resume.jsonl`
- `04_mcp_auth_refresh.jsonl`
- `05_probe_ready_catalog.json`
- `06_probe_unauthenticated_and_0600_warning.json`
- `07_daemon_workspace_snapshot_undecided_and_trusted.jsonl`

All golden fixtures are verified byte-for-byte against live `pike` output on every `./scripts/check.sh` run. Regenerate them directly from `pike` (or a caller-supplied `PIKE_BIN`) via `./scripts/update_host_golden.sh` (or `PIKE_UPDATE_GOLDEN=1`).
