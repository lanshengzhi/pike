# ADR-0004: Execution Authority and Unified Tool Authorization

- Status: accepted

Project Trust controls whether Pike loads project resources. Even full tool access leaves that choice with the operator because loading a project can itself start local programs. An undecided headless workspace stays untrusted. Conversely, trusting the project grants no Tool Approval. The operator’s startup [tool exclusions](../tools.md) constrain Tool Selection even when an External Host changes Execution Policy during the session.

## Authorizing the operation

The [Tool Pipeline](../../tests/tools/ToolRouteTest.cpp) centralizes policy decisions for the frontends. A direct call must match a declaration from its Inference Request and remain callable on that route. Discovery, promotion and replay confer no execution permission. `tool_call` resolves its target, and `codemode` submits each nested call separately. Approving arbitrary JavaScript in advance would ask the operator to predict which paths or services it will reach. Execution Policy allows `tool_search` and the outer script without a second approval.

Pike validates arguments and resolves targets before asking. When a direct call must wait for an MCP server to connect, it runs alone in its batch so later calls cannot overtake an operation whose definition is still unknown. A [Lifecycle Hook](0013-lifecycle-hooks.md) can rewrite arguments. The displayed target, subsequent checks and actual effect can diverge when a path or service changes during the call.

A multi-file call presents all targets for one decision. Each underlying read, edit or write takes the stricter of its own rule and the batch rule, falling back to category rules when neither applies. The strictest result governs the call. This prevents batching from bypassing a restriction. Approval covers the target set even when execution can succeed on only some entries.

An MCP tool call can take effect before the service returns an error. Under L4 Q437 and L6 Q86, Pike sends it once even when session or credential recovery succeeds. A new call runs through the Tool Pipeline with the current declarations, arguments, targets, policy and approvals.

## Waiting for a decision

Pike serializes Tool Approvals and checks policy again at the front of the queue. A Session Grant can settle later requests in its scope without duplicate prompts. The [Host Protocol](../host-protocol.md#execution-policy-and-project-trust) requires a preset or a complete category map for each replacement. The Session Channel checks the candidate against launch authority before publishing it. Rejection preserves grants and the open approval. A successful replacement clears those grants and reevaluates the open approval without rewriting Session Genesis. A required approval fails closed when no interaction handler is available. MCP elicitation asks a separate question that policy cannot answer for the operator.

Declining a tool skips unstarted calls in the same direct batch so the model can adapt to feedback. A decline with feedback inside `codemode` stops the script. The Prompt Run can continue in either case. Cancelling the approval interrupts the run.

## Limits of enforcement

Tool Selection limits declarations. A selection containing only a helper can still leave indirect MCP tools reachable. Project or service changes can also outlive the facts used to grant approval. Treat a previously granted scope with care when changing the workspace or replacing a service.

These checks govern dispatch. Canonical paths distinguish workspace access from outside access, and additional read roots confer no write privilege. They cannot confine a shell or a remote service. A command pattern or an MCP server’s read-only hint cannot prove what the operation will do. OS isolation requires separate controls.

## File publication and cancellation

Pike records each target's [File Version](../../GLOSSARY.md) before approval, including for an unread file. It compares that version before publication. A mismatch stops the write. A missing target requires an atomic no-replace rename. For existing files we accept the interval between comparison and rename without cross-process locking. These checks apply independently of cancellation and follow [L3b Q66–67](https://github.com/lanshengzhi/pike/issues/226#issuecomment-8211333404) and [L6 Q81](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8253811595).

If the worker wait expires before a write starts, Pike reports `not_started`. The [shared exit deadline](../usage.md#exit-cleanup) also covers workers still running after the cancellation wait. Pike names unresolved writes on stderr at expiry.

A workspace file write stages a private temporary file next to its target and publishes it with one atomic rename. That rename is the [cancellation boundary](../../GLOSSARY.md). Before it, cancellation unlinks staging and reports `definitely_no_effect`. After it, or when an in-flight replacement completes within the bounded settle wait after cancellation, Pike reports the write (`took_effect`) rather than discarding its result because the run was interrupted. When the filesystem stays stuck past that bound (2 seconds), Pike reports `unknown` and ignores any late completion for reporting purposes, so a late write can never turn an already reported `unknown` into a second result or make an earlier `definitely_no_effect` untrue. Abandoning an offloaded worker job is never treated as proof that the job stopped. For multi-file `edit_many`, stopping after earlier entries were published reports `success: false` with `took_effect` and explicit written and unwritten lists; a stuck timeout reports `unknown` without listing any file as unwritten. An interrupted Codemode script reports nested calls still running at script abort with conservative `unknown` effect while workers honor cancellation before publication.

Ordinary workspace writes trade stable-media durability for bounded, interruptible publication: they keep temp-plus-rename atomicity and process-crash consistency without per-write `fsync` (L3b Q68, L4 Q125, L6 Q77–Q79). Project Trust and stored MCP OAuth credentials keep their required `fsync` before publication.
