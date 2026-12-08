# ADR-0003: Versioned Pike-Native Host Protocol and Per-Thread Resident Daemon Attachment

- Status: accepted

**External Hosts** integrate with Pike's **Headless Core** over a new, versioned, transport-agnostic Pike-native **Host Protocol** (`pike --mode host` over stdio and `daemon_attach_host` over a **Resident Daemon** `AF_UNIX` socket) rather than extending legacy Pi-compatible `--mode rpc` or adopting generic ACP. An **External Host** (such as T3 Code's `packages/provider-pike`) may explicitly start and supervise an instance-scoped **Resident Daemon** on a private Unix socket (or connect to an explicitly configured external user daemon), opening one `AF_UNIX` connection per attached thread to preserve `ADR-0001`'s 1:1 exclusive **Resident Session** attachment without per-frame session multiplexing.

## Considered Options

- **Extend legacy `--mode rpc` in place**: Reuses existing Pi-compatible camelCase NDJSON framing, but drags forward Pi-specific naming, unilateral push semantics, and dropped `ReadModelPatch` projections while risking regressions for existing Pi-compatible consumers.
- **Adopt generic ACP (with or without vendor extensions)**: Standardizes basic turn streaming across hosts, but forces prompt-wrapper instruction injection and hides Pike's native **Tool Exposure**, **Session Genesis** prefix-cache stability, **Background Jobs**, and **Script Execution** semantics.
- **Per-thread standalone `pike` subprocess over stdio**: Isolates crashes per thread and avoids daemon coordination, but cold-starts a process and HTTP/MCP connections per thread and kills **Background Jobs** whenever a thread subprocess exits.
- **Single multiplexed `AF_UNIX` socket carrying `session_id` per frame**: Minimizes file descriptors per host instance, but introduces head-of-line backpressure between noisy tool output and interactive **Interaction Requests**, diverges from stdio `--mode host` framing, and weakens `ADR-0001`'s 1:1 connection-to-session ownership model.

## Consequences

- Legacy `--mode rpc` remains frozen for Pi-compatible consumers; all new **External Host** capabilities land on the snake_case **Wire Struct**-derived **Host Protocol** (`request` / `response` / `event` / `host_request` + `host_response`).
- The **Host Protocol** `event` stream projects the full `ReadModel` snapshot on attach followed by monotonically numbered `ReadModelPatch` deltas; missing projection primitives (live `ToolCallDelta`, explicit `turn_id`, and **Interaction Request** lifecycle) are added directly to **Headless Core**'s **Read Model** so built-in interactive frontends and **External Hosts** share one state machine.
- `initialize` exchanges `pike_version`, a monotonic integer `protocol_version` (starting at `1`), and `capabilities[]` feature flags (fail-fast on major mismatch, graceful feature degradation within a major version), complemented on the T3 Code side by `model-manifest.json` (`checksVersionAtHandshake: true`).
- `ADR-0001` continues to govern CLI invocations (never implicit auto-spawn under `--daemon=auto`). Host-supervised scoped **Resident Daemons** are explicitly started on a private socket with explicit `--max-sessions` / `--idle-ttl`, bound to parent lifetime on Linux (control pipe EOF or `PR_SET_PDEATHSIG`) to prevent orphans on `SIGKILL`, and shut down cleanly via `daemon_shutdown`.
- `daemon_attach_host` accepts structured session-creation parameters in its JSON payload (keeping CLI `FindDaemonBypassReason` intact). Unexpected client disconnect interrupts any active **Prompt Run** and cancels pending **Interaction Requests** while keeping detached **Background Jobs** alive and retaining keyed **Resident Sessions** until **Quiescent** and expired; destructive changes (`cwd` or frozen genesis drift, archive, delete) explicitly call `daemon_close_session` and reopen from the JSONL **Session Locator**.
- Short-lived, tool-disabled host utility calls (such as T3 Code `textGeneration`) reuse ephemeral sessions on the same **Resident Daemon** to share its warm `HttpClient` pool.
