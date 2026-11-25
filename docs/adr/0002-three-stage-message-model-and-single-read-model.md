# Three-Stage Message Model and Single ReadModel Projection

Status: accepted

## Context

Coupling persisted session history directly to provider wire payloads leaks product-specific state (compaction boundaries, branch summaries, runtime context deltas, tool spillover metadata) into model adapters, while exposing internal session objects or multiple event channels to frontends prevents late-joining clients from reconstructing in-flight state.

## Decision

1. **Three-stage message boundary:** Session history is recorded as typed `ConversationRecord` entries, compiled by a stateless, cache-monotonic `ContextCompiler` (freezing genesis instructions/tools, appending runtime deltas, masking stale observations, and planning cache breakpoints), and passed to `pike_ai` strictly as a product-neutral `InferenceRequest`.
2. **Single `SessionCommand` / `ReadModel` frontend boundary:** Frontends (`pike_frontend_cli`, `pike_frontend_tui`, `AcpServer`, and `DaemonServer` clients) interact with `pike_session` exclusively through `SessionChannel` by submitting `SessionCommand` intents and observing a single versioned `ReadModel` stream (`ReadModelBase` snapshot + ordered `ReadModelPatch` deltas) satisfying `Apply(Base, Patches...) == Snapshot()`. `pike_session` contains zero terminal escape sequences or UI state.
