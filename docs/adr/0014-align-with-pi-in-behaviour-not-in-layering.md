# ADR-0014: Align with Pi in Behaviour, Not in Layering

- Status: accepted

Pi is the reference for how Pike behaves: where Pi has an answer, Pike takes it, and a deliberate difference is written down with its reason. Pi's package layout is not a reference. Pike's structure changes only when fixing a defect needs it.

## Considered Options

- **Also copy Pi's packages, as new `host`, `agent`, `term`, `mcp`, and `codemode` layers**: Rejected. Pi splits packages because it publishes them separately for SDK users and extension authors. Pike ships one binary and has neither. A comparison of the two code bases on 2026-12-25 found no defect that the new layers would fix, and a seam inside a layer (`include/pike/<layer>/internal/`) gives the same testability for much less.
- **Fix defects only and never move code**: Rejected. Some defects exist because a decision has no single owner. Patching each symptom leaves the next one to be found.

## Consequences

- A structural proposal names the defect it fixes. "Pi has a package for it" is not enough.
- Pi has two harnesses, `packages/coding-agent` and `packages/durable`, and they sometimes disagree. Pike picks one per question and says which.
