# Three-Stage Message Model and Single ReadModel Projection

Status: accepted

## Context

Coupling persisted session history directly to provider wire payloads leaks product-specific state (compaction boundaries, branch summaries, runtime context deltas, tool spillover metadata) into model adapters, while exposing internal session objects or multiple event channels to frontends prevents late-joining clients from reconstructing in-flight state.

## Decision

1. **Three-stage message boundary:** Session history is recorded as typed `ConversationRecord` entries (preserving interleaved assistant blocks, thought signatures, and tool activation/removal deltas), compiled by a stateless, cache-monotonic `ContextCompiler` (freezing genesis instructions/tools, appending compact runtime deltas, keeping committed completed turns and tool outputs immutable without mutating prior tool outputs while coalescing adjacent user prompts only across elided aborted/error assistant turns, and planning cache breakpoints), and passed to `pike_ai` strictly as a product-neutral `InferenceRequest`.
2. **Single `SessionCommand` / `ReadModel` frontend boundary:** Frontends (CLI and TUI) interact with `pike_session` exclusively through `SessionChannel` by submitting `SessionCommand` intents and observing a zero-copy `ReadModelBase` snapshot plus ordered `ReadModelPatch` deltas satisfying `Apply(Base, Patches...) == Snapshot()`. `Headless Core` (`pike_session` and below) contains zero terminal escape sequences or UI state.

## Considered Options

- **Persist provider-shaped message payloads directly.** Rejected: ties session storage to one provider's schema and forces destructive history edits for compaction, breaking prompt-cache monotonicity and multi-provider replay.
- **Apply in-flight observation masking to historical tool outputs during context compilation.** Rejected: mutating earlier tool results mid-trajectory—even in quantized token steps—invalidates KV-cache prefixes from the earliest masked record onward and induces re-read loops on long-context models (empirically confirmed in issue #75). Context growth is instead bounded at tool execution time (`Read Budget`, `Output Spill`) and across turns by `Context Compaction` against the model's context window (anchored on measured provider `TokenUsage` with per-model `compaction.model_overrides`).
- **Expose multiple push event streams or direct session pointers to frontends.** Rejected: breaks deterministic snapshot reconstruction and leaks UI state into `Headless Core`.

## Consequences

`pike_ai` stays decoupled from session storage and product policies, any frontend can attach or reattach cleanly from a single `ReadModelBase` snapshot, and `scripts/check_architecture_rules.py` plus `cmake/ArchitectureBoundary.cmake` mechanically block UI dependencies or terminal escapes in `Headless Core`.

*Refinement ([ADR-0010](./0010-stateless-auto-backgrounding-bash-kernel-and-rolling-spill.md)):* Session state separates `turn_settled()` (`Settled`, keeping interactive input unlocked) from `quiescent()` (`Quiescent`: `turn_settled() && !has_active_background_jobs()`), `ReadModel` projects active `Background Job` summaries, and `ToolOutcome` carries explicit `ToolErrorPresentation` so `PromptRun::NormalizeOutcome` preserves tool-rendered failure bodies without prepending framework error prefixes.

*Refinement (Cache Routing Key):* `ContextCompiler` computes `CachePlan::routing_key` explicitly from `PromptCacheScope` (`prefix` by default: `pike-p-<sha256(system, tools)[:32]>`, `session`: `session_id`, or `off`: empty), and OpenAI protocol adapters (`openai_chat_completions`, `openai_responses`) project `CachePlan::routing_key` exclusively onto `prompt_cache_key` with no fallback to `InferenceRequest::session_id`. Using a deterministic prefix hash rather than a random `session_id` or omitting `prompt_cache_key` preserves sticky replica routing within multi-turn sessions (zero mid-session cache wipeouts) while enabling cross-session Turn-1 KV-cache reuse for repeated runs in the same workspace; per-provider `providers.<name>.prompt_cache_scope` (`"prefix" | "session" | "off"`) provides an explicit escape hatch for high-concurrency session sharding or strict proxies that reject `prompt_cache_key`.
