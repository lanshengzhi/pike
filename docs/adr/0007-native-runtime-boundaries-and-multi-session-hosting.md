# Native Runtime Boundaries and Standalone Hosting

Status: accepted

## Context

Pike must run standalone with zero mandatory background services, support deterministic offline testing, persist searchable branched session histories across workspaces, and host interactive TUI and headless CLI sessions cleanly without coupling to an external gateway or embedded scripting runtime.

## Decision

1. **Direct in-process inference (`pike_ai`):** `ModelRouter` resolves provider/model identities against the discovered, locally cached `Model Catalog` ([ADR-0008](./0008-discovered-model-catalog-and-provider-credentials.md)) and streams each `InferenceRequest` directly to native provider protocols (`Cancel(OpId)` + `Session Affinity`) with lazy credential resolution and an in-process `MockAdapter` for deterministic offline replay.
2. **Append-only JSONL persistence (`JsonlSessionStore`):** Branched `Conversation History` trees persist as append-only version-3 session JSONL files (`<timestamp>_<id>.jsonl`) under XDG `<data_dir>/sessions/--<encoded-cwd>--/` directories (or an explicit `--session-dir` / `PIKE_SESSION_DIR`) with lazy file creation on first record, in-place DAG branching (`id`/`parentId`), workspace-scoped listing and search, and direct `.jsonl` open/export/import.
3. **Single-session in-process composition (`SessionChannel`):** `SessionChannel` (`SessionChannel::Open`) directly owns the `EventLoop`, `HttpClient`, `ProviderAdapter`, `OffloadPool`, `ToolPipeline`, `SessionMcpAttachment`, and `SessionCoordinator` in a fixed RAII destruction order (`coordinator -> mcp -> pipeline -> offload_pool -> adapter -> http_client -> loop`), while keeping `SessionCoordinator` private behind the `SessionCommand` + `ReadModel` seam for all frontends (TUI, `-p`, `--mode json`, `--mode rpc`). User extensibility uses MCP (`stdio` and Streamable HTTP), Skills, Prompt Templates, Themes, and machine JSON/RPC protocols rather than an in-process scripting VM (model-facing, stateless, process-isolated `Script Execution` is bounded separately in [ADR-0012](./0012-process-isolated-quickjs-codemode-sandbox.md)).

## Considered Options

- **Mandatory external model-gateway or database service.** Rejected: breaks standalone execution, complicates deployment, and degrades offline test determinism.
- **Embedded scripting runtime (e.g. JS/Lua VM) for extensions.** Rejected: expands attack surface, binary complexity, and state coupling across the single-threaded reactor when MCP and declarative resources already cover extensibility cleanly. (This prohibition applies to in-process extension/plugin hosts; stateless, process-isolated model tool orchestration is governed by [ADR-0012](./0012-process-isolated-quickjs-codemode-sandbox.md).)

## Consequences

Every runtime capability remains self-contained in one native binary, testable offline in-process, and shareable across CLI and TUI frontends through identical `SessionChannel` contracts.
