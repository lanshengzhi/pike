# Local Model Gateway Contract

Status: accepted (supersedes [ADR-0006](./0006-magpie-inference-gateway.md))

## Context

[ADR-0006](./0006-magpie-inference-gateway.md) established `magpie` as Pike's sole online Model Gateway, keeping provider accounts, credentials, protocol translation, and upstream routing outside Pike while retaining offline deterministic testing via `MockAdapter`.

Aligning the rest of Pike with `pi` ([ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md)) exposes gaps in the initial `pike_ai` ↔ `magpie` wire subset: `MagpieGateway` currently encodes text-only Chat Completions messages, drops `ThinkingBlock::signature`, collapses `xhigh`/`max` into `"high"`, omits prompt-cache usage and cost fields, and parses only a minimal Model Catalog. Without upgrading this contract, the Model Gateway would block `pi` parity in multimodal `read` / `@image` / Codemode `image()`, thinking round-trips, context/cost reporting, and model selection.

## Decision

Retain a single **local Model Gateway** as Pike's sole online inference boundary (no in-process provider auth, `/login`, `auth.json`, or `models.json`), generalize gateway configuration beyond hardcoded `magpie` defaults, and upgrade the `pike_ai` ↔ Model Gateway contract to cover the full inference surface required by `pi`:

1. **Gateway discovery and configuration.** Auto-discover a local `magpie` gateway by default (`$XDG_CONFIG_HOME/magpie/settings.json` port, falling back to `http://127.0.0.1:3425`, verified via `/api/hello` and `/v1/models`), while allowing any compatible local Model Gateway to be configured via settings or environment overrides (`PIKE_GATEWAY_URL`, `PIKE_GATEWAY_KEY`, retaining `PIKE_MAGPIE_URL` / `PIKE_MAGPIE_KEY` as aliases). `MockAdapter` (`PIKE_PROVIDER=mock`) remains the sole offline test path.
2. **Multimodal message content.** `ModelMessage`, `InferenceRequest`, and gateway request encoding support structured content arrays carrying both `TextBlock` and `ImageBlock` (base64 data + MIME type) in user messages and tool results.
3. **Lossless thinking and signature round-trip.** `ThinkingLevel` maps the full `pi` set (`off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`) without collapsing `xhigh` or `max` into `high`, clamped against the model's advertised capabilities. Opaque `ThinkingBlock::signature` and `TextBlock::signature` values received from the gateway are preserved in `ConversationRecord` and round-tripped back on subsequent turns.
4. **Granular usage, cache accounting, and cost.** Stream decoding and `TokenUsage` carry `input`, `output`, `cacheRead`, `cacheWrite`, optional `cacheWrite1h`, optional `reasoning`, `totalTokens`, and optional per-component `cost` (with support for prompt-cache retention hints such as `PIKE_CACHE_RETENTION`).
5. **Rich Model Catalog metadata.** `ModelInfo` carries `id`, display `name`, gateway-reported `provider`/group, `input_modalities` (text, image), supported `reasoning_levels`, `context_window`, `max_output_tokens`, and optional pricing/cache metadata, supporting `pi`-compatible `--model`, `--models`, `--list-models`, `/model`, `/scoped-models`, and model cycling. When a gateway advertises non-LLM model types (classifiers or image generators), the catalog and Codemode `models.*` bridge may forward them through the same gateway boundary.
6. **Session Affinity and non-blocking streaming.** Requests continue to send the Session Affinity header (`X-Magpie-Session` or configured gateway affinity header) for upstream cache and routing stability, and `ProviderAdapter::Stream` executes as a reactor-native non-blocking operation on the `EventLoop` ([ADR-0012](./0012-reactor-native-async-core-and-scoped-nested-pump.md)).

## Considered options

- **Add direct multi-provider SDK adapters inside `pike_ai`.** Rejected: duplicates provider authentication, token refresh, rate-limit routing, and wire translation across every vendor protocol, contradicting Pike's minimal-core gateway architecture.
- **Keep the initial text-only OpenAI Chat Completions subset.** Rejected: permanently blocks multimodal images, thinking signatures, `xhigh`/`max` reasoning levels, and accurate cache/cost accounting required for `pi` parity.

## Consequences

- `pike_ai` remains free of provider credentials, OAuth flows, and per-vendor wire dialects (`Anthropic`, `Google`, `Bedrock`, etc.); adding a new upstream provider never requires changing Pike.
- Any local gateway paired with Pike (starting with `magpie`) must expose the extended OpenAI-compatible catalog, multimodal content, thinking signature, and cache-usage fields to unlock those corresponding `pi` features; missing optional fields degrade gracefully (e.g. text-only modality or zero cost).
- `MockAdapter` and recorded `.sse` fixtures gain coverage for image inputs, thinking signatures, `xhigh`/`max` levels, and cache usage/cost so all new wire contracts stay verified offline.
