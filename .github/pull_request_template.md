## Summary

<!-- The smallest view that makes the change clear: a tree, call flow, state
     transition, or diff sketch. Link the originating issue when there is one. -->

## Agentic Ergonomics

See [`docs/adr/0005-agentic-ergonomics.md`](docs/adr/0005-agentic-ergonomics.md).

- [ ] **Prior Alignment** — reuses or adds canonical glossary terms; one obvious entry point.
- [ ] **Low Edit Friction** — change is local; no incidental refactor or manual generated-file sync.
- [ ] **Safe Change Surface** — boundaries and failure paths are explicit; no partial state.
- [ ] **Granular Deterministic Verification** — a targeted test or command proves the behavior; no hidden live dependency.
- [ ] **High-SNR Diagnostics** — failures expose code, location, and a next action with bounded output.
- [ ] **Loop Latency & Context Budget** — no avoidable full-suite run, unbounded log, or context increase.

If a box cannot be checked, state the reason and the follow-up issue.

## Evidence

<!-- Before/after output, test command, latency measurement, or screenshot.
     Prefer execution-based evidence over prose. -->

- **Before:**
- **After:**

## Merge Danger

**Door:** <!-- one-way or two-way -->

<!-- What makes it reversible or not? -->

**Blast Radius:** <!-- one word -->

<!-- Which users, modules, sessions, or workflows are affected? -->
