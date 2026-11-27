# Native Runtime Boundaries and Multi-Session Hosting

Status: accepted

## Context

Pike must run standalone with zero mandatory background services, support deterministic offline testing, persist searchable branched session histories across workspaces, host isolated concurrent root and child subagent sessions, and integrate with both local terminals and external editors without coupling to an external gateway or embedded scripting runtime.

## Decision

1. **Direct in-process inference (`pike_ai`):** `ModelRouter` resolves provider/model identities against the discovered, locally cached `Model Catalog` ([ADR-0008](./0008-discovered-model-catalog-and-provider-credentials.md)) and streams each `InferenceRequest` directly to native provider protocols (`Cancel(OpId)` + `Session Affinity`) with lazy credential resolution and an in-process `MockAdapter` for deterministic offline replay.
2. **Embedded transactional persistence (`SqliteSessionStore`):** Branched `Conversation History` trees and workspace-scoped full-text indexes persist in embedded SQLite WAL under XDG directories via batched `snake_case` `Wire Struct` transactions, with portable archive export/import.
3. **Multi-session `WorkspaceEngine` & bounded-depth `Subagent` isolation:** `WorkspaceEngine` hosts concurrent root and bounded-depth child subagent sessions over shared inference, offload, and persistence infrastructure while isolating each session's workspace, toolset, and inherited authorization policy—materializing uncommitted workspace trees into isolated worktrees for mutating workers.
4. **Transport-agnostic hosting without an embedded scripting runtime:** Interactive CLI/TUI frontends and external editors attach over `SessionChannel` (in-process or via the optional local `AF_UNIX` `Workspace Daemon`) or standard ACP JSON-RPC 2.0 with socket backpressure. Extensibility uses MCP (`stdio` and Streamable HTTP), Skills, Prompt Templates, Themes, and machine JSON/RPC protocols rather than an in-process scripting VM.

## Considered Options

- **Mandatory external model-gateway or database daemon.** Rejected: breaks standalone execution, complicates deployment, and degrades offline test determinism.
- **Embedded scripting runtime (e.g. JS/Lua VM) for extensions.** Rejected: expands attack surface, binary complexity, and state coupling across the single-threaded reactor when MCP and declarative resources already cover extensibility cleanly.
- **Single-session global runtime.** Rejected: prevents concurrent subagents and multi-client attach/detach over a shared daemon.

## Consequences

Every runtime capability remains self-contained in one native binary, testable offline in-process, and shareable across CLI, TUI, ACP, and daemon clients through identical `SessionChannel` contracts.
