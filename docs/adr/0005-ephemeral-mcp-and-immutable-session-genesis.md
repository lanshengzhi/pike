# ADR-0005: Immutable Session Genesis and Evolving Context

- Status: accepted

Session Genesis preserves the original instructions, Tool Schemas and Skill visibility. Rewriting that record after a reload or a change in available tools would make earlier calls appear to have run under different instructions. The working directory and host workspace context belong in a separate, session-static suffix. Keeping them out of the cacheable Prompt Prefix lets equivalent sessions share a prefix without promising a cache hit.

## What the model sees

Pike stages changes together for the next inference as a Runtime Context Delta on the active branch. An early stop can preserve newly promoted tools without recording a temporary loss of tools during shutdown. Changes to instructions can reach the model at the message tail. A Tool Selection Delta can change declarations without adding a reminder. Replay folds earlier changes into the base at Context Compaction so the branch retains its effective context even after the original messages leave the Active Window.

Immutable history still permits different declarations on successive requests. A complete set of current schemas is the portable default, at the cost of possible cache misses when a schema changes. Native updates require explicit opt-in per route because a gateway may support additions without supporting removals or redefinitions. Pike can rebuild the base when an update cannot express the change. Replaying a promotion restores only what current Tool Selection and Tool Exposure permit. [ADR-0004](0004-execution-policy-and-tool-approval-gate.md) governs each execution.

## What stays live

MCP connections have a shorter lifetime than history. An External Host can supply servers independently of Project Trust. Explicit definitions take precedence over discovered names, and project files cannot claim the reserved `t3-code` name. Pike keeps host-supplied connection headers and environment overrides in memory, outside the Session Store, prompt summaries and Read Model configuration. Shell overrides apply only to that session’s command children so sessions sharing a daemon do not inherit one another’s environment.

Pike can replace one connection or request fresh credentials through the [Host Protocol](../host-protocol.md) without restarting unrelated servers. A credential change alone needs no history entry. An inference during reconnection can still see declarations disappear and later return. Direct declarations and restored promotions can delay the first request, while other servers can connect in the background until discovery or a call needs them.
