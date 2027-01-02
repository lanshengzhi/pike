# ADR-0002: Isolated Script Execution and Branch-Scoped State

- Status: accepted

Pike starts a separate Worker process for each Script Execution. Launching the running Pike executable keeps both ends of the private protocol in step even if the installation changes. Scripts have no direct filesystem or network access. Each nested operation goes back through the [Tool Pipeline’s authorization checks](0004-execution-policy-and-tool-approval-gate.md). Pike owns the deadline and pauses it while a nested call waits for Tool Approval or an MCP server waits for the operator’s answer.

Pike builds the Worker environment from scratch. [L6 Q42–43](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8253595416) and [L5 Q295](https://github.com/lanshengzhi/pike/issues/228#issuecomment-8250266186) allow only a validated `TZ` for local dates. Provider and MCP credential sources take precedence over the time zone. The Worker loads the time zone, checks descriptors and limits, then installs its filter. Production builds cap address space at 512 MiB and honor tighter inherited limits. If isolation fails, Pike reports `worker_failed` before any nested operation. The syscall audit can still select its diagnostic mode when invoking the Worker directly.

Pike checks Worker messages before dispatch. Tool calls and discovery share increasing positive request numbers. The Worker may report `completed`, `script_error`, `memory_limit` or `cpu_limit`. Pike ends and reaps the Worker after completion and checks the remaining pipe data before publishing the result. An invalid message, including a second completion or trailing data, ends the script with `worker_failed`, cancels queued work and discards the proposed Script Store changes. Already running calls have up to three seconds to settle.

The Script Store belongs to the branch. Pike checks the entire proposed delta against the existing Store, counting replacements and deletions before enforcing the limits. Pike records bounded changes from `store()` as Conversation Records outside the model-visible conversation and replays them from the branch root. This costs more than replaying only the Active Window, but a cursor saved before Context Compaction must still work after resume. A fork inherits state at the cut and can then change it independently.

A Script Execution may receive at most 64 MiB cumulative logical nested results and discovery replies. Overflow is spilled to one Output Spill file and summarized with its path; text is omitted with an explicit marker, structured JSON is never cut mid-value, and nested effects remain reported independently of delivery failure.

Only a script that finishes with `completed` commits its Script Store writes. Discarding those writes on failure, timeout or interruption cannot roll back a file edit or remote operation that a nested call already performed. Retrying the script can repeat those effects.

Pike fixes `codemode.mode` when the session opens because switching modes can replace much of the declaration list at once. OpenAI Responses, including Codex, uses grammar-constrained JavaScript input. Other adapters use JSON. Pike does not silently retry a rejected grammar as JSON because that would change the model’s calling convention and request prefix during recovery.
