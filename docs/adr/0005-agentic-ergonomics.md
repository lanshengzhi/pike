# Adopt Agentic Ergonomics as a Repository Engineering Standard

Status: accepted

## Context

Pike is developed primarily by coding agents. Without explicit engineering criteria, changes silently degrade navigability, introduce duplicated schemas or compatibility shims, or add slow/flaky checks while optimizing local proxies.

## Decision

Evaluate repository structure, contracts, diagnostics, and verification loops against six dimensions (a repository property, distinct from Pike's runtime UX):

1. **Prior Alignment:** One canonical domain vocabulary (`GLOSSARY.md`), `snake_case` wire contracts, and one authoritative entry point per concept; eliminate synonym drift, legacy aliases, and parallel APIs.
2. **Low Edit Friction:** Behavior changes stay local to one declarative source (`Wire Struct`, `CMakeLists.txt`, or spec table) and its nearby test, with zero hand-synced mirrors.
3. **Safe Change Surface:** Explicit module boundaries, compile-time `static_assert` invariants, fail-closed checks, and tested failure paths; hard-to-reverse choices get an ADR.
4. **Granular Deterministic Verification:** Named tests selectable via `-tc`, 100% offline deterministic execution (`ModelRuntime::CreateMock`, `OffloadPool::CreateInline`, recorded `.sse` fixtures, fake MCP servers), and ASan/UBSan coverage.
5. **High-SNR Diagnostics:** Structured `ErrorCode` + `file:line` frame chains, bounded redacted output, and explicit retries/failures (no bare `assert()` or silent fallbacks).
6. **Loop Latency & Context Budget:** Sub-second targeted test loops and concise documentation that points to source code rather than duplicating thresholds, flags, or schemas.

## Considered Options

- **Turn it into a local coding-style checklist.** Rejected: most dimensions are emergent, cross-module properties; local style rules invite proxy optimization.
- **Gate CI on live model calls.** Rejected: CI enforces only fast, offline, deterministic invariants (`scripts/check_*.py`, compiler flags, offline tests).

## Consequences

Mechanical invariants are enforced in `scripts/check_*.py` and `CMakeLists.txt`; design judgement stays in review. Source code remains the single source of truth so context cost and documentation drift stay near zero.
