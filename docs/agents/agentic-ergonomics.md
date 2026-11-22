# Agentic Ergonomics

Status: accepted, Phase 0. This is a repository engineering standard, not a
coding-style guide and not a description of pike's runtime UX.

## Definition

Agentic Ergonomics is the degree to which this repository lets a coding agent,
with only general engineering priors and the repository's public docs and
tools, discover its contracts, make a local and controlled change, run
targeted deterministic checks, and act on structured feedback within bounded
time and context, without human navigation, translation, or rescue.

The normative vocabulary lives in [`GLOSSARY.md`](../../GLOSSARY.md). This
document defines the review evidence and lifecycle gates.

## Scope

In scope:

- repository layout and module boundaries;
- public headers, command surfaces, and error contracts;
- domain vocabulary, documentation, and ADRs;
- build, dependency, and test entry points;
- fixtures, diagnostics, and the verification loop.

Out of scope:

- model capability or prompt design;
- pike's runtime session UX, ReadModel, tool safety, or TUI behavior;
- a promise that every agent will succeed without judgement.

Humans still provide intent, policy, credentials, and approval for irreversible
actions. The standard removes navigation, translation, and rescue work, not
human responsibility.

## Dimensions

### 1. Prior Alignment

The repository uses one canonical vocabulary and one obvious entry point for
each concept, so an agent can map the task onto existing conventions instead
of inventing a parallel model.

Evidence:

- every new public concept reuses a `GLOSSARY.md` term or adds one;
- one canonical name per concept, with alternatives recorded under `_Avoid_`;
- README, `--help`, and the nearest module doc lead to the implementation
  without reading unrelated layers.

Anti-patterns: synonym drift, parallel APIs for the same intent, clever names
that require reading the implementation, docs that assume memorized context.

### 2. Low Edit Friction

A behavior change is local, explicit, and free of incidental churn. Friction is
measured by how much unrelated code and wiring an agent must touch, not by the
number of changed lines.

Evidence:

- one behavior change touches one module and its nearby test;
- no generated file requires a manual edit or hand-synchronized copy;
- no unrelated refactor is mixed into the change;
- public headers expose only what the caller needs.

Anti-patterns: god files, hidden coupling, code generation with manual
follow-up, configuration that must be repeated in several places, drive-by
renames.

### 3. Safe Change Surface

A change exposes its blast radius before it lands and fails closed. Architecture
boundaries, generated artifacts, test fixtures, and destructive operations are
explicit rather than discovered after the fact.

Evidence:

- layer and dependency checks pass;
- failure paths are tested and leave no partial state;
- tests do not write into the repository or depend on execution order;
- destructive scripts and migrations require an explicit command and are
  documented;
- irreversible decisions are recorded in an ADR.

Anti-patterns: tests that mutate tracked files, hidden global state, unvalidated
generated output, failure paths that leave a half-migrated tree, "just run this
script" recovery.

### 4. Granular Deterministic Verification

A single behavior can be checked without running the whole system, and repeated
runs with the same inputs produce the same result.

Evidence:

- a named test, target, or fixture can be selected directly;
- the default test path is offline and does not require credentials or an
  external daemon;
- recorded streams and fixed fixtures replace live provider dependencies;
- repeated runs do not depend on sleeps, timing races, or shared ports;
- full-suite verification remains available as the integration gate, and the
  same suite runs in CI under ASan and UBSan with any finding aborting the
  run (`PIKE_SANITIZE_ADDRESS` / `PIKE_SANITIZE_UNDEFINED`).

Anti-patterns: whole-suite-only feedback, network-dependent tests, arbitrary
sleeps, order-dependent state, tests that pass only on a developer machine.

### 5. High-SNR Diagnostics

A failure tells the agent what failed, where, and what to do next, with bounded
output. It does not require log archaeology or natural-language guesswork.

Evidence:

- structured `ErrorCode` and source location (`file:line`) are available;
- the message names the failed contract and a next action;
- stdout, stderr, and trace output are bounded and redact credentials;
- tests fail with the exact case, input, and frame rather than a generic
  assertion;
- retries and fallbacks are explicit, not silent.

Anti-patterns: bare `assert(false)`, prose-only errors, stack dumps without a
frame, silent retries, logs that require guessing which request failed.

### 6. Loop Latency & Context Budget

The edit, build, targeted check, and diagnosis loop has a measured budget, and
the information an agent must read stays bounded.

Evidence:

- incremental build and targeted test latency are measured as p50/p95, not
  asserted from a single run;
- documentation and diagnostics stay within a deliberate context budget;
- test output is filtered on success and truncated only with an explicit
  pointer to the full log;
- regressions in loop time or context cost are recorded as debt.

Anti-patterns: clean-build-only feedback, full-suite runs for one behavior,
unbounded logs, docs that repeat implementation details, optimising a proxy
metric while making the real loop slower.

## Lifecycle gates

| Stage | Requirement | Enforcement |
| --- | --- | --- |
| Design | New domain terms update `GLOSSARY.md`; hard-to-reverse choices get an ADR | Review |
| Implementation | The six dimensions are considered; behavior has a targeted deterministic test | Review |
| Review | PR template answers the six dimensions and links evidence | Review; reviewer may block |
| CI | Mechanical invariants only: architecture boundaries, compiler invariants, offline tests | Blocking |
| Release | Audit the standard and metrics; record drift or debt | Maintainer |
| Maintenance | Monthly sample audit; quarterly fresh-agent benchmark | Maintainer |
| Deprecation | Remove or update glossary terms, ADR references, and docs links | Review |

CI must not judge whether a change is "agent friendly". It enforces mechanical
invariants; judgement stays in review.

## Rollout

```text
Phase 0  Glossary, standard, ADR, PR template. No new gates.
Phase 1  PR template is advisory for two releases.
Phase 2  Promote only stable, mechanical checks (for example whitespace and docs-link checks) to blocking CI.
Phase 3  Quarterly fresh-agent benchmark as a trend report, not a merge gate.
```

An exception must be stated in the PR with a reason and a follow-up issue. A
silent skip is not an exception.

## Metrics

Establish a baseline for two to four weeks before setting numeric thresholds:

- targeted loop latency: edit to incremental build to one named test, p50/p95;
- filter coverage: whether new tests are selectable by name rather than
  requiring the full suite;
- stability: failure rate over ten consecutive full-suite runs;
- agent cost: success rate, tool calls, elapsed time, context tokens, and human
  rescue in the fixed benchmark.

Only metrics that are stable and mechanically observable may later become CI
gates. The others remain review evidence or trend reports.

## Benchmark

The fixed task set is intentionally small:

1. add a test that is selectable by name;
2. fix an existing failing test;
3. add a configuration field and its documentation;
4. rename a domain concept and update every reference.

Run the set with fresh agents that have no repository memory and only public
docs, `--help`, and the code. Use at least two agent families when available.
Record success, tool calls, elapsed time, context tokens, and whether a human
had to navigate or rescue. Do not run live agents in ordinary CI; use an
explicit budget and credentials.

## Ownership

The maintainer owns this standard and the quarterly audit. PR authors provide
the evidence. Any reviewer may block on a dimension that is not satisfied.
`ergonomics` and `ergonomics-debt` labels track improvements and accepted debt
once those labels exist in the tracker.

Changes to this standard or to a binding gate require maintainer review; a
change to the decision itself requires an ADR update.

## Related documents

- [`ergonomics-baseline.md`](./ergonomics-baseline.md) — empirical baseline metrics, fresh-agent benchmark results, and recorded ergonomics debt.
- [`GLOSSARY.md`](../../GLOSSARY.md) — authoritative vocabulary.
- [`docs/adr/0005-agentic-ergonomics.md`](../adr/0005-agentic-ergonomics.md) — the binding decision.
- [`AGENTS.md`](../../AGENTS.md) — operational rules and verification loop.
