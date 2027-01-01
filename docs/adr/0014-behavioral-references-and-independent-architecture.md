# ADR-0014: Behavioral References and Independent Architecture

- Status: accepted

Pike uses [Pi](https://github.com/earendil-works/pi) as its primary reference for behavior. Compare the specific operation in the relevant Pi implementation. Its coding agent and durable harness can make different choices about the same interaction. Identify which behavior informs the decision and why it fits Pike. Consult [Hax](https://github.com/OleksandrChekhovskyi/hax) for simplicity, Unix composition and the native terminal experience.

## Why the architecture is independent

Familiar behavior reduces surprises for operators and callers. Copying a package boundary as well would import constraints from another product's distribution, extension model and runtime. Pike ships a single Linux executable and owns its product scope, security guarantees and implementation boundaries.

Waiting for a visible failure can make a structural problem more expensive to correct. A change can be justified by conflicting ownership, duplication, coupling, weak isolation, difficult verification or a demonstrated risk to maintainability. Weigh the improvement against the cost of moving code, changing callers and proving that behavior is preserved.

## Consequences

Use executable tests to show the behavior Pike chooses. Explain ordinary differences in the intent of the change. Record a lasting, costly design trade-off in the ADR that owns the decision. A reference project changing its behavior does not change Pike's contract automatically.
