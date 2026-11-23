# Pin Upstream pi Spec Snapshots with Exhaustive Parity Manifests and Zero-Codegen Wire Structs

Status: accepted

## Context

Under [ADR-0008](./0008-pi-external-parity-and-runtime-boundaries.md), Pike is an explicit functional subset of `pi` (`https://github.com/earendil-works/pi`), targeting external behavioral and format parity except for two boundaries: delegating upstream inference/provider accounts to a local Model Gateway ([ADR-0011](./0011-local-model-gateway-contract.md)) and excluding in-process Node.js/TypeScript extensions and packages ([ADR-0002](./0002-self-contained-dependencies-and-embedded-quickjs.md)).

Without a machine-checked contract anchoring Pike to a specific `pi` release, two forms of lifecycle rot compound over time:

1. **Upstream spec drift:** `pi` adds or evolves fields and contracts, and Pike cannot mechanically distinguish between fields that are *intentionally excluded* (per ADR-0008 / ADR-0011) versus fields that were *silently missed*.
2. **Internal implementation drift:** Hand-rolled `glz::generic` lookups, runtime key lists, and reference documentation drift apart across edits, while legacy compatibility shims accumulate dead migration debt.

At the same time, Pike's engineering rules require 100% offline deterministic CI (never assuming a sibling `../pi` checkout exists on CI runners) and low edit friction without generated files requiring manual synchronization ([ADR-0005](./0005-agentic-ergonomics.md)).

## Decision

Adopt a three-layer, zero-codegen Schema-First / Schema-Driven contract governance model anchored to pinned `pi` releases:

1. **Pinned `Spec Snapshot` (`spec/pi/`):** Pin read-only upstream `pi` schemas under `spec/pi/schemas/` alongside `spec/pi/upstream.json` recording `upstream_repo`, the pinned release tag (starting at `v1.6.0`), and exact `upstream_commit`. A local sync helper (`scripts/sync_pi_spec.py`) refreshes snapshots from an explicit tag and supports `--check --ref HEAD` previewing against a local `pi` checkout without mutating the repository. All tests and CI run 100% offline against the pinned `Spec Snapshot`.
2. **Exhaustive `Parity Manifest` (`spec/pi/parity/`):** For each `Spec Snapshot`, maintain a `Parity Manifest` that exhaustively partitions every upstream field/capability into disjoint sets:
   - `supported` — implemented in Pike, bound to a declarative C++ `Wire Struct`, and documented;
   - `excluded` — intentionally outside Pike's scope with an explicit boundary reference (`ADR-0008`, `ADR-0011`, or `ADR-0013`) and reason;
   - `deferred` — planned for parity, linked to a tracking issue.
   Any unclassified upstream key fails `scripts/check_pi_parity.py` closed in `scripts/check.sh` (L2 finish gate) and CI `lint`.
3. **Zero legacy debt:** Pike does not carry deprecated upstream compatibility aliases or legacy migration shims (for example `queueMode`, `websockets`, legacy object-form `skills`, or `retry.maxDelayMs`). Upstream fields marked `deprecated: true` are classified as `excluded` by default and rejected by `check_pi_parity.py` if accidentally listed under `supported`.
4. **Zero-codegen C++ `Wire Struct` bidirectional verification:** Keep external boundary parsing/serialization in declarative C++ `Wire Struct` types using `glaze` compile-time reflection (extending the `ToolWireSchemas.cpp` pattern to `SettingsWire` and future boundaries such as `keybindings`, `theme`, `--mode json/rpc`, and JSONL v3). `scripts/check_pi_parity.py` mechanically verifies four-way alignment: `Spec Snapshot` ↔ `Parity Manifest` ↔ C++ `Wire Struct` + excluded-key table ↔ reference documentation (`docs/settings.md`, etc.).
5. **Three-state runtime key triage on `pi`-interoperable inputs:** Because Pike holds both `supported` and `excluded` sets from the upstream `Spec Snapshot`:
   - `supported` keys parse into the typed `Wire Struct`;
   - `excluded` keys (valid `pi`-only settings or deprecated upstream keys) are silently ignored on load and preserved on write-back so `pi` files interoperate cleanly without false warnings;
   - truly unknown keys absent from the upstream `Spec Snapshot` (such as typos) emit a high-SNR `ResourceDiagnostic` warning without aborting load.
   Pike's own output surfaces and documentation coverage checks remain strictly fail-closed.

## Considered options

- **Read `/home/lansy/Work/github/pi` directly during tests and CI.** Rejected: breaks offline deterministic CI and ties verification to developer machine layout.
- **Generate C++ structs and parsers from JSON Schema.** Rejected: introduces cross-language codegen templates, build-chain churn, and friction with `-fno-exceptions -fno-rtti` and custom merge semantics, violating [ADR-0005](./0005-agentic-ergonomics.md)'s low-edit-friction principle.
- **Maintain only a `supported` allowlist and silently ignore all other upstream keys.** Rejected: hides upstream additions and makes it impossible to distinguish deliberate exclusions from silent parity regressions, or valid `pi`-only keys from user typos.
- **Preserve legacy `pi` migration shims (`MigrateRawSettingsObject`).** Rejected: Pike carries zero historical migration debt; accepting deprecated aliases duplicates contract surface without user value.

## Consequences

- `spec/pi/upstream.json`, `spec/pi/schemas/settings.schema.json`, and `spec/pi/parity/settings.parity.json` establish the first vertical slice at `pi v1.6.0`, achieving `45 supported / 16 excluded / 0 deferred`.
- Upgrading to a newer `pi` release tag becomes a deterministic workflow: run `scripts/sync_pi_spec.py --ref <new-tag>`, let `check_pi_parity.py` surface every newly added or removed upstream field, classify each explicitly in the `Parity Manifest`, update the C++ `Wire Struct` and docs, and land with full offline verification.
- Subsequent external boundaries (`keybindings.schema.json`, `theme.schema.json`, `--mode json/rpc`, and JSONL v3) follow this same snapshot + manifest + `Wire Struct` template rather than inventing per-module conventions.
