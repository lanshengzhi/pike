# Discovered Model Catalog and Private Provider Credential Store

Status: accepted

## Context

Compiling a static vendor model list into C++ causes permanent catalog drift: newly released models and local or self-hosted gateway routes (such as OpenAI/Anthropic-compatible local proxies, LiteLLM, or vLLM) miss capability metadata, stale prices fabricate spend, uncredentialed built-in providers clutter model pickers, and tests pin obsolete model IDs. At the same time, requiring shell environment variables for every API key breaks non-login and headless harnesses, while putting secrets inside shareable `config.json` risks leaking credentials. Pike must remain standalone and gateway-agnostic (ADR-0007) while delivering fast offline startup and explainable degradation (ADR-0005).

## Decision

1. **No compiled-in model ID list:** Remove the hardcoded model catalog and `LookupBuiltinPricing()` fallback. Built-in vendor definitions (`anthropic`, `openai`, `gemini`, `openrouter`) act strictly as `Provider Preset`s (protocol + default endpoint + default env var), remaining inactive until credentialed or explicitly configured.
2. **Four-tier `Model Catalog` truth model with `Metadata Provenance`:** Assemble each active provider's catalog through one deep module with explicit precedence:
   - operator-declared model entries in `config.json` (`declared`),
   - live `/models` discovery (`discovered`) backed by a per-provider disk cache in `state_dir` with TTL and `If-None-Match` ETag (`304`) revalidation (`cached`),
   - lightweight model-family heuristics for well-known context/reasoning ceilings without ever guessing prices (`heuristic`),
   - explicit `unknown` when a field is absent across all layers.
3. **First-class `unknown` semantics & visibility split:** Unknown `pricing` is distinct from `free` and is omitted/shown as unknown rather than fabricated. Unknown `context_window` disables proactive threshold compaction, emits an actionable diagnostic (pointing to `config.json` declaration), and retains reactive overflow compaction on `kContextLengthExceeded`. Model pickers (`pike --list-models`, `/model`, `/scoped-models`) show only ready routes; provider management surfaces (`pike provider list`, `/provider`, `pike --list-models --all`) show uncredentialed presets dimmed with their missing-credential reason. Zero ready providers yields an empty catalog and an actionable onboarding hint rather than a fabricated default model.
4. **Private `Provider Credential Store` & uniform protocol auth:** Persist operator-entered API keys and gateway tokens in `$XDG_DATA_HOME/pike/provider-credentials.json` with strict `0600` permissions (refusing group/world-readable files or symlinks) and locked atomic writes, keeping `config.json` secret-free. Resolve credentials uniformly across all four wire protocols in priority order: explicit environment variable (`api_key_env` / preset env) > `Provider Credential Store` > unauthenticated loopback (`localhost`, `127.0.0.1`, `[::1]`). Keep adapters gateway-agnostic while honoring advertised `modalities.input` and full `reasoning_levels` (including `xhigh`/`max`) end to end.
5. **Single provider-onboarding engine across CLI and TUI:** Expose `pike provider {list,add,remove,login,logout,test}` and TUI `/provider` over one shared validation, live `/models` probe, and persistence seam so entering a gateway URL and key immediately verifies connectivity and discovers selectable models without restart.

## Considered Options

- **Keep a compiled or bundled `catalog.json` seed updated per release.** Rejected: still drifts between releases, couples tests to vendor model names, and masks stale pricing as authoritative.
- **Fetch an external third-party metadata registry (e.g. `models.dev`) by default.** Rejected for the core design: adds a hidden third-party network dependency and schema surface; the catalog module keeps a clean internal seam if optional enrichment for bare vendor APIs is ever added later.
- **Default unknown `context_window` to a fixed 128K constant and unknown `pricing` to `0`.** Rejected: silently mis-triggers or skips compaction on 32K/1M models and fabricates `$0.00` spend, violating ADR-0005.
- **Store API keys directly in `config.json` or require shell env vars only.** Rejected: inline secrets pollute shareable dotfiles; env-only auth fails in non-login and headless agent harnesses.

## Consequences

Cold headless (`-p` / `--mode json|rpc`) and `--offline` runs read the local catalog cache in 0ms without blocking on remote `/models`, while stale online sessions revalidate asynchronously via ETag `304`. Tests no longer pin vendor model IDs and instead verify routing, discovery, caching, and visibility against `MockAdapter` and `LoopbackHttpServer` fixtures. Existing `config.json` setups using `extra_headers` continue to work, while new setups can store gateway tokens cleanly in `provider-credentials.json` across any wire protocol.
