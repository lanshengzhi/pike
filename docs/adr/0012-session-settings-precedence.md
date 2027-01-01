# ADR-0012: Session Preferences and Effective Settings

- Status: accepted

Session Settings resolve the values used by inference and shown in the Read Model together. An External Host can change one session without writing the operator's [configuration](../configuration.md) or affecting other sessions in a Resident Daemon. The TUI settings menu also lets the operator save a preference. When project configuration overrides that save, the current session honors the choice and the TUI warns that new sessions will still see the project value.

## Preserving intent

A branch can record a model and thinking preference. Explicit launch choices take precedence on the initial open, including a resume selected at startup. Subsequent [branch switches](0007-session-lifecycle-branching-and-hydration.md) restore the selected branch's preferences. Session-only overrides survive a resource reload but stay out of history, so copying or reopening history cannot transfer them.

The requested thinking level can exceed what a model supports. Recording only the effective level would lose the request when a more capable model becomes available. A model-specific setting can also apply on a switch without erasing the underlying choice. An explicit `off` is a choice. A recorded choice takes precedence over a later assistant response because the response may have started before the operator changed the level.

## When a change takes effect

Model switches require an idle session to avoid changing models within one Prompt Run. Live settings apply at the next relevant decision, including retries. Changing retry policy leaves spent attempts and a delay already in progress intact. The retry switch and the attempt budget are independent.

Pike publishes related changes together so subscribers never see a new model paired with the previous model's thinking level. For an explicit model or thinking change, the live settings update precedes the corresponding history append when there is one. Observing that update therefore gives no assurance that the choice has been recorded for recovery.
