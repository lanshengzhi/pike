# Native Runtime Boundaries and Standalone Hosting

Status: accepted

## Context

Pike must run standalone with zero mandatory background services, support deterministic offline testing, persist searchable branched session histories across workspaces, and host interactive TUI and headless CLI sessions cleanly without coupling to an external gateway or embedded scripting runtime.

## Decision

1. **Direct in-process inference (`pike_ai`):** `pike::ai::ModelRuntime` is the sole public model/provider seam in `pike_ai`, resolving provider/model identities against its unified, locally cached `Model Catalog` ([ADR-0008](./0008-discovered-model-catalog-and-provider-credentials.md)) and streaming each `InferenceRequest` directly through private internal wire-protocol adapters (`AnthropicProtocolAdapter`, `OpenAiResponsesProtocolAdapter`, `GeminiProtocolAdapter`, `OpenAiChatProtocolAdapter`) with EventLoop millisecond idle-timeout enforcement, cooperative `CancelToken` + coroutine teardown cancellation, `Session Affinity`, lazy credential resolution, and an in-process `ModelRuntime::CreateMock(...)` (backed by the internal `Mock Adapter`) for deterministic offline replay. `SseParser` lives in `pike_support` for shared use across `pike_ai` and `pike_tools`, while `pike_ai` links `pike_config` strictly `PRIVATE` (zero `pike_config` headers in `include/pike/ai/**`).
2. **Append-only JSONL persistence (`JsonlSessionStore`):** Branched `Conversation History` trees persist as append-only version-3 session JSONL files (`<timestamp>_<id>.jsonl`) under XDG `<data_dir>/sessions/--<encoded-cwd>--/` directories (or an explicit `--session-dir` / `PIKE_SESSION_DIR`) with lazy file creation on first record, in-place DAG branching (`id`/`parentId`), workspace-scoped listing and search, and direct `.jsonl` open/export/import.
3. **Single-session in-process composition (`SessionChannel`):** `SessionChannel` (`SessionChannel::Open`) directly owns the `EventLoop`, shared `HttpClient`, `ModelRuntime`, `OffloadPool`, `ToolPipeline`, `SessionMcpAttachment`, and `SessionCoordinator` in a fixed RAII destruction order (`coordinator -> mcp -> pipeline -> offload_pool -> model_runtime -> http_client -> loop`), exposing `Models()` alongside `Submit()`, `Subscribe()`, and `Snapshot()` while keeping `SessionCoordinator` private behind the `SessionCommand` + `ReadModel` seam for all frontends (TUI, `-p`, `--mode json`, `--mode rpc`). User extensibility uses MCP (`stdio` and Streamable HTTP), Skills, Prompt Templates, Themes, and machine JSON/RPC protocols rather than an in-process scripting VM (model-facing, stateless, process-isolated `Script Execution` is bounded separately in [ADR-0012](./0012-process-isolated-quickjs-codemode-sandbox.md)).

## Considered Options

- **Mandatory external model-gateway or database service.** Rejected: breaks standalone execution, complicates deployment, and degrades offline test determinism.
- **Embedded scripting runtime (e.g. JS/Lua VM) for extensions.** Rejected: expands attack surface, binary complexity, and state coupling across the single-threaded reactor when MCP and declarative resources already cover extensibility cleanly. (This prohibition applies to in-process extension/plugin hosts; stateless, process-isolated model tool orchestration is governed by [ADR-0012](./0012-process-isolated-quickjs-codemode-sandbox.md).)

## Consequences

Every runtime capability remains self-contained in one native binary, testable offline in-process, and shareable across CLI and TUI frontends through identical `SessionChannel` contracts.
