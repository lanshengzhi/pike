# Three-Stage Message Model and Single ReadModel Projection

Status: accepted

## Context

Coupling persisted session history directly to provider wire payloads leaks product-specific state (compaction boundaries, branch summaries, runtime context deltas, tool spillover metadata) into model adapters, while exposing internal session objects or multiple event channels to frontends prevents late-joining clients from reconstructing in-flight state.

## Decision

1. **Three-stage message boundary:** Session history is recorded as typed `ConversationRecord` entries (preserving interleaved assistant blocks, thought signatures, and tool activation/removal deltas), compiled by a stateless, cache-monotonic `ContextCompiler` (freezing genesis instructions/tools, appending compact runtime deltas, applying step-quantized observation masking to preserve historical KV-cache prefixes, and planning cache breakpoints), and passed to `pike_ai` strictly as a product-neutral `InferenceRequest`.
2. **Single `SessionCommand` / `ReadModel` frontend boundary:** Frontends (CLI, TUI, ACP, and daemon clients) interact with `pike_session` exclusively through `SessionChannel` by submitting `SessionCommand` intents and observing a zero-copy `ReadModelBase` snapshot plus ordered `ReadModelPatch` deltas satisfying `Apply(Base, Patches...) == Snapshot()`, alongside explicit remote channel error/disconnect notifications. `Headless Core` (`pike_session` and below) contains zero terminal escape sequences or UI state.

## Considered Options

- **Persist provider-shaped message payloads directly.** Rejected: ties session storage to one provider's schema and forces destructive history edits for compaction or observation masking, breaking prompt-cache monotonicity and multi-provider replay.
- **Expose multiple push event streams or direct session pointers to frontends.** Rejected: breaks deterministic late-join reconstruction across in-process and remote daemon clients and leaks UI state into `Headless Core`.

## Consequences

`pike_ai` stays decoupled from session storage and product policies, any frontend can attach or reattach cleanly from a single `ReadModelBase` snapshot, and `scripts/check_architecture_rules.py` plus `cmake/ArchitectureBoundary.cmake` mechanically block UI dependencies or terminal escapes in `Headless Core`.
