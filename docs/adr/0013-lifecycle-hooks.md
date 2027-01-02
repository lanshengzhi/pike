# ADR-0013: Out-of-Process Lifecycle Hooks and Failure Semantics

- Status: accepted

Pike runs each Lifecycle Hook as a non-interactive command in a separate process. The startup cost buys fault isolation and lets operators use ordinary programs without maintaining plugin state in the session. Pike passes arguments directly to avoid implicit shell expansion. Hooks run with the operator’s privileges unless separately sandboxed. Pike filters known provider credential names and keeps session shell overrides separate. A child can still inherit other sensitive environment variables. A depth marker limits recursive hook invocation.

Project hooks require Project Trust. An explicit hook file replaces discovery and carries user authority, so the CLI resolves its path at invocation and the Resident Daemon requires an absolute path. Resolving it inside the session workspace would let a project supply its own privileged hooks.

## Ordering and authority

Synchronous hooks run in order, user before project, so each rewrite feeds the next hook and formatters avoid racing one another. Bounded asynchronous hooks can observe events but cannot decide their outcome.

Before execution, denial takes precedence over a forced question, which takes precedence over automatic approval. Only user or explicitly configured hooks can satisfy a policy `ask`. No hook can override a policy denial, and a forced question bypasses session grants. The [authorization gate](0004-execution-policy-and-tool-approval-gate.md) checks the operation, but some target information can still describe the path before a rewrite.

## Failure and output

A failed hook normally warns. A guard can fail closed before a prompt is committed or a tool executes. Compaction can take extra instructions but cannot be vetoed, and a stop hook can continue a Prompt Run only a bounded number of times. Hook context travels with tool results or in a Runtime Context Delta so it preserves call and result adjacency and leaves Session Genesis intact.

All Hook text for one outward result shares one 10,000-byte UTF-8 aggregate allowance including denial or ask explanations, feedback, context, replacement text, nested script feedback, separators and `<hook_context>` wrappers. Small batches stay verbatim; an over-budget batch saves its combined text to one Output Spill file and returns a bounded head and tail preview with the recovery path.

A post-execution hook can change what the model or a nested script receives. Pike can drop structured data and Output Spill references when rewriting a result. Live output, media and Script Store copies can still expose original content, and a failed hook can leave the original output visible. A post-execution rewrite therefore cannot guarantee confidentiality. Neither a rewrite nor a hook failure reverses the tool’s effects or changes its success status. Pike refreshes File Identity after post-execution formatting so the next edit recognizes the formatter’s changes.
