/# Adopt Agentic Ergonomics as a repository engineering standard

Status: accepted

## Context

`Agentic Ergonomics` appeared only as a slogan in `README.md` and `AGENTS.md`.
It had no glossary entry, review evidence, or lifecycle gate, so different
changes could claim the label while optimising unrelated proxies. The repository
needed a shared definition and an enforcement model that keeps judgement in
review and mechanical invariants in CI.

## Decision

Adopt the six-dimensional standard in
[`docs/agents/agentic-ergonomics.md`](../agents/agentic-ergonomics.md):

1. Prior Alignment
2. Low Edit Friction
3. Safe Change Surface
4. Granular Deterministic Verification
5. High-SNR Diagnostics
6. Loop Latency & Context Budget

The standard is a repository property, not pike's runtime UX. It is recorded in
`GLOSSARY.md`, enforced through a PR template and review evidence, and rolled
out in phases: documentation first, advisory review, then only stable mechanical
checks in CI, with a quarterly fresh-agent benchmark as a trend report.

## Considered options

- **Keep the slogan.** Rejected: not measurable and impossible to review
  consistently.
- **Turn it into a coding-style standard.** Rejected: most dimensions are
  emergent, cross-module properties; local lint rules would invite proxy
  optimisation and checklist theatre.
- **Block CI on all dimensions immediately.** Rejected: false precision and
  unnecessary friction before a baseline exists.
- **Use fresh agents only for evaluation.** Rejected: live model runs are useful
  as a trend, but must not become a credential-dependent merge gate.

## Consequences

Review now carries a small, explicit evidence burden. The standard and its
metrics need maintenance and periodic auditing. Phase 0 adds documentation and a
PR template only; no new blocking CI check is introduced. Mechanical checks may
be promoted later only when they are stable and observable. The benchmark is
budgeted separately and does not run in ordinary CI.
