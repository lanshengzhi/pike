# ADR-0002: Isolated Script Execution and Branch-Scoped State

- Status: accepted

Pike runs model-supplied JavaScript in a separate worker so a script failure can be contained outside the session process. Launching the running Pike executable keeps both ends of the private worker protocol in step even if the installation changes. Pike can pool idle workers to amortize startup, but each Script Execution gets a fresh JavaScript runtime. Scripts have no direct filesystem or network access. Each nested operation goes back through the [Tool Pipeline’s authorization checks](0004-execution-policy-and-tool-approval-gate.md). Both Pike and the worker pause the script timeout while a nested call waits for Tool Approval or an MCP server waits for the operator’s answer.

The Script Store belongs to the branch. Pike records bounded changes from `store()` as Conversation Records outside the model-visible conversation and replays them from the branch root. This costs more than replaying only the Active Window, but a cursor saved before Context Compaction must still work after resume. A fork inherits state at the cut and can then change it independently.

A Script Execution may receive at most 64 MiB cumulative logical nested results and discovery replies. Overflow is spilled to one Output Spill file and summarized with its path; text is omitted with an explicit marker, structured JSON is never cut mid-value, and nested effects remain reported independently of delivery failure.

Only a script that finishes with `completed` commits its Script Store writes. Discarding those writes on failure, timeout or interruption cannot roll back a file edit or remote operation that a nested call already performed. Retrying the script can repeat those effects.

Pike fixes `codemode.mode` when the session opens because switching modes can replace much of the declaration list at once. OpenAI Responses, including Codex, uses grammar-constrained JavaScript input. Other adapters use JSON. Pike does not silently retry a rejected grammar as JSON because that would change the model’s calling convention and request prefix during recovery.
