# Adopt Agentic Ergonomics as a Repository Engineering Standard

Status: accepted

## Context

Pike is developed primarily by coding agents. Without explicit engineering criteria, changes can silently degrade navigability, increase edit friction, or add flaky/slow checks while optimizing proxies.

## Decision

Evaluate repository structure, boundaries, diagnostics, and verification loops against six dimensions (a repository property, not Pike's runtime UX):

1. **Prior Alignment:** One canonical vocabulary (`GLOSSARY.md`) and one obvious entry point per concept; avoid synonym drift and parallel APIs.
2. **Low Edit Friction:** Behavior changes stay local to one module and its nearby test; no generated files or duplicated reference mirrors requiring manual sync.
3. **Safe Change Surface:** Explicit module boundaries, fail-closed checks, and tested failure paths that leave no partial state; irreversible choices get an ADR.
4. **Granular Deterministic Verification:** Named tests selectable directly (`-tc`), 100% offline deterministic defaults (`MockAdapter`, recorded fixtures, fake MCP servers), plus ASan/UBSan coverage.
5. **High-SNR Diagnostics:** Structured `ErrorCode` + `file:line` frame chains, bounded redacted output, and explicit retries/failures (no bare `assert()` or silent fallbacks).
6. **Loop Latency & Context Budget:** Fast incremental builds, targeted test filtering, and concise documentation that avoids repeating source code.

## Considered options

- **Turn it into a local coding-style guide.** Rejected: most dimensions are emergent, cross-module properties; local lint rules invite proxy optimization.
- **Gate CI on live agent runs.** Rejected: CI enforces only fast, offline, mechanical invariants (`scripts/check_*.py`, compiler flags, offline tests).

## Consequences

Mechanical invariants live in `scripts/check_*.py` and `CMakeLists.txt`; judgement stays in review. Source code and `spec/pi/` remain the single source of truth to keep context cost and drift near zero.
