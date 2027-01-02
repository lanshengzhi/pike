# ADR-0013: Out-of-Process Lifecycle Hooks and Failure Semantics

- Status: accepted

Pike runs each Lifecycle Hook as a non-interactive command in a separate process. The startup cost buys fault isolation and lets operators use ordinary programs without maintaining plugin state in the session. Pike passes arguments directly to avoid implicit shell expansion. Hooks run with the operator’s privileges unless separately sandboxed. Pike filters known provider credential names and keeps session shell overrides separate. A child can still inherit other sensitive environment variables. When `PIKE_HOOK_DEPTH` indicates recursion and Hooks are configured, Pike refuses to open the Session. A nested invocation can explicitly use `--no-hooks`.

Project Hooks require Project Trust. An explicit Hook file replaces discovery and carries user authority, so the CLI resolves its path at invocation and the Resident Daemon requires an absolute path. Resolving it inside the session workspace would let a project supply its own privileged Hooks.

Pike validates the entire applicable configuration before opening a Session. Host mode requires an explicit Hook file. A Session binds each command to its executable and checks the file identity again before launch. Invalid discovery and invalid explicit files both fail startup. Reload validates a candidate before publication. A rejected candidate leaves the previous authorized checks in force. Revoking Project Trust removes project Hooks immediately, even when another file prevents reload. Project Hooks can lower the user’s stop continuation limit. Each Hook owns its sandbox settings.

## Ordering and authority

Synchronous hooks run in order, user before project, so each rewrite feeds the next hook and formatters avoid racing one another. Bounded asynchronous hooks can observe events but cannot decide their outcome.

Before execution, denial takes precedence over a forced question, which takes precedence over automatic approval. Only user or explicitly configured hooks can satisfy a policy `ask`. No hook can override a policy denial, and a forced question bypasses session grants. The [authorization gate](0004-execution-policy-and-tool-approval-gate.md) checks the operation, but some target information can still describe the path before a rewrite.

## Failure and output

A synchronous `pre_tool_use` failure blocks the operation. A failed `user_prompt_submit` check prevents submission. A failed `stop` check ends the Prompt Run with an error and no continuation. A deliberate stop denial can request a bounded continuation. Pike runs the final check at the limit and reports `budget_exhausted` if it still denies. The limit ranges from 0 to 32 and defaults to 3. Prompt and stop Hooks can opt into advisory failures with `on_error: "warn"`. Asynchronous observers, compaction and post-tool failures warn. Hook context travels with tool results or in a Runtime Context Delta so it preserves call and result adjacency and leaves Session Genesis intact.

A missing command, failed isolation, timeout, lost child status, nonzero exit other than the exit-2 shorthand, or invalid event output counts as a failure. Exit 0 with empty stdout passes. Exit 2 with nonempty stderr supplies the reason for a denial on blocking events. Print mode writes Hook failures and system messages to stderr. JSON and Host events carry the Hook status and entries.

All Hook text for one outward result shares one 10,000-byte UTF-8 aggregate allowance including denial or ask explanations, feedback, context, replacement text, nested script feedback, separators and `<hook_context>` wrappers. Small batches stay verbatim; an over-budget batch saves its combined text to one Output Spill file and returns a bounded head and tail preview with the recovery path.

A post-execution hook can change what the model or a nested script receives. Pike can drop structured data and Output Spill references when rewriting a result. Live output, media and Script Store copies can still expose original content, and a failed hook can leave the original output visible. A post-execution rewrite therefore cannot guarantee confidentiality. Neither a rewrite nor a hook failure reverses the tool’s effects or changes its success status. Pike refreshes File Identity after post-execution formatting so the next edit recognizes the formatter’s changes.
