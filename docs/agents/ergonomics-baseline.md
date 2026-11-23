# Agentic Ergonomics Empirical Baseline

Recorded: 2026-11-22 (post-Steps 1–4 remediation).

This document records Pike's first empirical baseline against the metrics and
fixed benchmark defined in [`agentic-ergonomics.md`](./agentic-ergonomics.md).

## Targeted Loop Latency (Debug `build/dev`, post-Step 1)

| Workflow | Samples | Min | p50 | p95 | Max | Prior Baseline | Improvement |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm no-op `./scripts/check.sh "*Result*"` | 10 | 134.1 ms | 135.8 ms | 139.6 ms | 140.2 ms | 8,383 ms | 61.9× |
| Warm single-file edit (`Result.cpp` → `./scripts/check.sh "*Result*"`) | 5 | 1,362.4 ms | 1,389.7 ms | 2,786.3 ms | 3,105.6 ms | — | — |
| Full `./scripts/check.sh` gate | 3 | 13.57 s | 13.59 s | — | 13.70 s | 19.17 s | 1.41× |
| `scripts/check_variant_visitors.py` | — | — | 134.5 ms | — | — | 4,586.9 ms | 34.1× |
| `scripts/check_architecture_rules.py` | — | — | 383.9 ms | — | — | 1,475.4 ms | 3.8× |

## Stability & Filter Coverage

Measured over 10 consecutive full-suite runs (post-Step 4a `LoopbackHttpServer`
fix `89b86c3`):

- Debug `./build/dev/pike_tests`: **10/10 PASS** (p50 `10.53 s`).
- Release `./build/release/pike_tests`: **10/10 PASS** (p50 `10.05 s`).
- Release `CurlDriver` + `LoopbackHttpServer` stress: **25/25 PASS** (p50
  `346.5 ms`).
- Filter coverage: **100%** (all test cases selectable by `-tc` name; `0`
  skipped in full run).

## Codebase & Context Budget (post-Steps 2–3b Decomposition)

All three `>3,000`-LOC files were decomposed into cohesive internal units:

- `src/tools/ToolPipeline.cpp`: `4,213 → 1,301` LOC
- `src/frontend/tui/TuiApp.cpp`: `3,361 → 1,159` LOC
- `src/session/JournalWriter.cpp`: `3,226 → 903` LOC

Largest remaining `.cpp` file is `src/session/SessionCoordinator.cpp` (`1,901`
LOC); **0 files exceed 2,000 LOC**.

## Fresh-Agent Benchmark

Executed against the 4 fixed tasks in
[`agentic-ergonomics.md`](./agentic-ergonomics.md) in isolated git worktrees
with no prior repository memory (agent family: Gemini 4 Neon):

| # | Fixed Task | Outcome | Human Rescue | Notes & Findings Surfaced |
| --- | --- | --- | ---: | --- |
| 1 | Add a test selectable by name | **PASS** | 0 | Discovered and fixed missing `kRecursionLimitExceeded` in `ErrorCodeFromName`. |
| 2 | Diagnose & fix an existing failing test | **PASS** | 0 | Surfaced `CapturedEvent` `{{?}}` diagnostic blind spot and concurrent worktree `FetchContent` cache race. |
| 3 | Add a configuration field & docs | **PASS** | 0 | 4 files touched; surfaced missing `settings.json` doc subsection and `UpdateUserSettings` unit test gap. |
| 4 | Rename a domain concept across repo | **PASS** | 0 | 25 files cleanly renamed, 0 `_Avoid_` synonym drift, full `./scripts/check.sh` + `clang-tidy` green. |

Overall: **4/4 (100%) success, 0 human navigation or rescue**.

## Recorded Ergonomics Debt

Low-priority backlog items tracked against the baseline (refreshed 2026-11-23):

1. **Completed decompositions (cleared):** `SessionCoordinator.cpp` (1,901 → 947 LOC), `CodemodeSandbox.cpp` (1,739 → 527 LOC), `McpOAuth.cpp` (1,681 → 704 LOC), and `MagpieGateway.cpp` (split into `MagpieGateway.cpp`, `MagpieCatalog.cpp`, `MagpieRequestEncoding.cpp`).
2. **Completed `pi v1.6.0` Schema-Driven / `Wire Struct` governance (cleared):** Pinned `Spec Snapshot` + `Parity Manifest` + mechanical 4-way checks (`scripts/check_pi_parity.py`) for `settings.schema.json` ([`docs/settings.md`](../settings.md)), `keybindings.schema.json` ([`docs/keybindings.md`](../keybindings.md)), and `theme.schema.json` ([`docs/themes.md`](../themes.md)); migrated `--mode json`/`rpc`, JSONL v3 journal codec, and `mcp.json` onto declarative `glaze` `Wire Struct`s with zero legacy migration debt ([ADR-0013](../adr/0013-pi-schema-snapshot-and-parity-manifest.md)).
3. **Completed L1 `check.sh` targeted relink optimization (cleared):** Decoupled `pike_tests` build dependencies in `CMakeLists.txt` and added exact fail-closed doctest XML + transitive macro scanning in `scripts/check.sh` (`scripts/test_check_sh.py`), avoiding `pike` relinks on unit-only targeted filters (up to 1.87× faster warm loop) while guaranteeing E2E/PTY binaries stay fresh.
4. **Remaining backlog:**
   - Second agent family run of the fixed 4-task fresh-agent benchmark per [`agentic-ergonomics.md`](./agentic-ergonomics.md) ("at least two agent families when available").
   - Track remaining deferred `keybindings` (44 actions) and `theme.export` parity items under `#28`.
   - Add `Spec Snapshot` + `Parity Manifest` coverage for `--mode json`/`rpc` (including tracking `pi v1.6.0` `get_entries` / `get_tree` commands) and JSONL v3 once upstream or derived schema artifacts are pinned.

## Related documents

- [`agentic-ergonomics.md`](./agentic-ergonomics.md) — repository standard,
  dimensions, and benchmark definition.
- [`docs/adr/0005-agentic-ergonomics.md`](../adr/0005-agentic-ergonomics.md) —
  the binding decision.
- [`GLOSSARY.md`](../../GLOSSARY.md) — authoritative vocabulary.
- [`AGENTS.md`](../../AGENTS.md) — operational rules and verification loop.
