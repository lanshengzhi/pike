# ADR-0002: Codemode Boundaries — Branch-Scoped Script Store and Provider-Scoped Freeform Grammar

- Status: accepted

To expand Pike's `codemode` multi-tool orchestration capabilities without breaking **Script Execution** isolation or **Session Genesis** prefix stability, we persist `store()`/`load()` state as branch-scoped **Conversation Records** (forming the **Script Store**) rather than in-worker memory or a separate KV file, and we enable grammar-constrained Freeform JS input (`// @options:` + raw JS) strictly on supporting OpenAI Responses/Codex **Provider Adapters** with no implicit retry fallback.

## Considered Options

- **Keep `store/load` inside a long-lived worker process or external KV file**: Simpler write path, but violates **Script Execution**'s stateless process-isolated model, leaks state across failed runs and session forks, and breaks deterministic resume from the **Session Store**.
- **Truncate Script Store replay at Compaction Boundary**: Bounds replay work on huge sessions, but silently drops live cursors and IDs stored before **Context Compaction**; replaying from the branch root keeps store semantics predictable.
- **Enable Freeform grammar universally or auto-fallback on provider rejection**: Hides protocol differences behind one wire shape, but non-OpenAI providers do not support Lark custom tools, and mid-turn fallback retries would invalidate **Session Genesis** KV-cache prefixes and add hidden error-recovery state.
- **Allow mid-session `codemode.mode` (`on` ↔ `only`) hot-switching**: Adds runtime flexibility, but mutating all declared **Tool Schemas** mid-session breaks append-only prefix caching; locking `codemode.mode` at **Session Genesis** keeps the model-visible prefix stable.

## Consequences

- **Script Store** writes are recorded incrementally as a non-model-visible **Conversation Record** only when a **Script Execution** ends in `completed` (enforcing 256 KiB per value and 1 MiB total per branch); failed, timed-out, or aborted scripts discard all writes.
- Reconstructing a script's initial **Script Store** always replays the active branch from its root, so **Context Compaction** never erases persisted keys and forked branches remain isolated.
- OpenAI Responses/Codex **Provider Adapters** declare `codemode` as a grammar-constrained `custom` tool accepting raw JS with an optional first-line `// @options:` directive, while Anthropic, OpenAI Chat, and Gemini keep the JSON **Tool Schema** (`{ code, timeout_ms, max_output_tokens }`).
- `codemode` is active by default (`default_active = true`, opt-out via `--tools -codemode` or an explicit positive `--tools` allowlist); when active, `codemode.mode` defaults to `on` (skipping redundant `Codemode:` hints on core built-in tools while decorating non-built-in dynamic tools with output schemas) and supports `only` (hiding callable direct tools while leaving `model-only` tools such as `tool_search` declared), frozen at **Session Genesis**.
- **External Host projection & child-work ownership**: **External Hosts** (such as T3 Code's `packages/provider-pike`) project `codemode` as a single `dynamic_tool` (`toolName: "codemode"`) timeline item carrying body-free Pike wire telemetry (`CodemodeCallWire` including `"awaiting_approval"` / `awaiting_interaction_id`, and `CodemodeDetailsWire` including `spill_elided_bytes` and **Script Store** summary fields) rather than flooding the timeline with sibling items for routine nested calls (only nested **Tool Approvals** surface separate inline approval rows). Pike adds no native in-session subagent tool: multi-agent delegation stays exclusively on the host's `app_owned` MCP layer (e.g., T3 Code's `t3-code` MCP declaring `orchestrator_capabilities`, `delegate_task`, and `task_status` as `direct`), callable inside `codemode` under the same unified **Execution Policy** gate (`ADR-0004`).
