# Pike

Pike is an autonomous coding-agent runtime for model-driven software engineering in a user's workspace. This context defines its core execution model, conversation and inference boundaries, verification loop, and interactive presentation surfaces.

## Language

### Architecture, Execution, and Verification Loop

**Verification Loop**:
The closed-loop feedback cycle through which an agent edits, compiles, filters tests, and diagnoses failures with high signal-to-noise ratio.
_Avoid_: CI pipeline, parity gate, test suite

**Agentic Ergonomics**:
The degree to which a repository lets a coding agent with only general engineering priors and the repository's public docs and tools discover its contracts, make a local and controlled change, run targeted deterministic checks, and act on structured feedback within bounded time and context, without human navigation, translation, or rescue.
_Avoid_: agent-friendly, LLM-friendly, developer experience

**Headless Core**:
The conversation, tool orchestration, and session-state capability independent of any user interface or terminal presentation.
_Avoid_: UI-driven runtime, mixed controller-view engine, owner facade

**Task**:
A lazy, single-owner asynchronous unit of work that suspends and resumes deterministically on the event loop and tears down in-flight work if destroyed before completion.
_Avoid_: detached future, background fiber, callback chain

**CancelToken**:
A cooperative cancellation capability passed down an asynchronous operation tree so an upstream abort notifies every active wait or computation immediately.
_Avoid_: global stop flag, ad-hoc boolean pointer

**OffloadPool**:
The bounded background execution facility that runs isolated, pure-value CPU or disk computations off the event loop and delivers their results back onto the main reactor turn.
_Avoid_: shared-state thread pool, ad-hoc worker thread

**Fullscreen Mode**:
The default interactive terminal presentation mode using the alternate screen buffer with a scrollable transcript viewport, overlays, and exit transcript output.
_Avoid_: Alt-screen hack, fixed-viewport UI

**Main-Screen Mode**:
The interactive terminal presentation mode on the primary screen where finalized output flows into native terminal scrollback, with state-driven clear-and-replay on session switches, visibility toggles, and resize.
_Avoid_: Permanent immutable scrollback, append-only terminal

### Configuration, Trust, and Resources

**Context File**:
A Markdown instruction file discovered from the user configuration directory and workspace ancestor directories to guide the agent in the system prompt.
_Avoid_: Instruction doc, repo rules file

**Project Trust**:
The operator's saved or per-run authorization deciding whether a working directory's local configuration and resources may load at startup.
_Avoid_: Workspace sandbox, tool approval prompt

**Skill**:
A named capability bundle of instructions and optional supporting files whose summary is advertised in the system prompt and whose full instructions are loaded on demand.
_Avoid_: Plugin, extension module

**Prompt Template**:
A reusable Markdown prompt exposed as a slash command that expands with positional arguments when invoked.
_Avoid_: Macro, canned message

### Conversation, Context, and Inference

**Conversation Record**:
A domain fact recorded in an ongoing session history, including session genesis, runtime context deltas, user prompts, assistant turns, tool executions, user shell executions, checkpoints, subagent executions, branch summaries, and compaction boundaries.
_Avoid_: Provider message, wire payload, raw JSON line

**Session Genesis**:
The Conversation Record written once at the start of a session that freezes its initial system prompt and declared tool schemas so subsequent turns preserve an append-only prefix.
_Avoid_: Mutable system message, retroactive header edit

**Runtime Context Delta**:
A Conversation Record capturing mid-session resource updates or newly activated tools without mutating earlier frozen context.
_Avoid_: Retroactive system rewrite, in-place history edit

**Context Compiler**:
The stateless policy step that selects, orders, formats, masks stale observations, and plans cache breakpoints across a branch's Conversation Records into the model-visible window for a single inference call.
_Avoid_: Session store reader, provider serializer, history mutator

**Observation Masking**:
The deterministic replacement of large, stale tool execution outputs outside the recent token window with compact summary placeholders during Context Compilation, leaving stored history untouched.
_Avoid_: Destructive history truncation, lossy log deletion

**Context Compaction**:
The replacement of an old model-visible prefix with a structured summary while retaining the recent suffix and its complete tool-call/tool-result pairs.
_Avoid_: History deletion, assistant-text copy

**Compaction Boundary**:
A Conversation Record that carries the replacement summary, the first-kept record identity, and the retained-suffix size so repeated compaction and resume rebuild the same model-visible context.
_Avoid_: Session reset, checkpoints directory

**Inference Request**:
The standardized, product-neutral model input consisting of system instructions, model messages, tool schemas, sampling parameters, session identity, and Cache Plan sent to a Provider Adapter.
_Avoid_: Session history, conversation record variant

**Cache Plan**:
The explicit prompt-caching policy on an Inference Request specifying cache retention lifetime and stable prefix breakpoints across system instructions, tool declarations, and conversation messages.
_Avoid_: Implicit provider heuristic, scattered cache flags

**Model Router**:
The in-process routing boundary that resolves `<provider>/<model>` identities against the Model Catalog and dispatches each Inference Request directly to its configured Provider Adapter with lazy credential resolution.
_Avoid_: External gateway daemon, provider singleton

**Model Catalog**:
The set of model identities and known capabilities available to the runtime, combining built-in offline metadata with operator-configured provider routes.
_Avoid_: Provider configuration, endpoint list

**Provider Adapter**:
Pike's inference boundary for streaming an Inference Request directly to a model protocol and emitting normalized events and terminal outcomes.
_Avoid_: External proxy daemon, session manager

**Mock Adapter**:
The built-in deterministic Provider Adapter that replays recorded streams or scripted turns and errors without network access.
_Avoid_: External mock server, test-only stub

**Session Affinity**:
The association of inference requests with a session so that an upstream provider or gateway can recognize turns belonging to that session for prompt caching and routing.
_Avoid_: Session metadata, auth token

### Session Lifecycle and State Projection

**WorkspaceEngine**:
The multi-session runtime owner that hosts concurrent root and child sessions over shared inference, offload, and persistence infrastructure while isolating each session's workspace, worktree, toolset, and authorization policy.
_Avoid_: Global session singleton, per-UI engine copy

**Subagent**:
A bounded-depth child session delegated by a parent session under a focused role (`explore`, `worker`, or `reviewer`) that executes in its own context and sandbox—optionally inside an isolated worktree—and returns a synthesized result to its parent.
_Avoid_: Unbounded recursive prompt, shared-context thread

**Session Coordinator**:
The session-lifetime owner responsible for command admission, active branch selection, activity serialization, and coordinated history commits.
_Avoid_: God session object, UI controller

**Prompt Run**:
The single-request lifecycle object governing one admitted user prompt from initial model streaming through tool batches, structured recovery, queued message injection, and terminal completion.
_Avoid_: Session boolean flags, raw agent loop, Turn Engine

**Aborted**:
The terminal outcome of a Prompt Run that ended because the operator interrupted it — distinct from Error, which reports a failure. An aborted run is not a failure.
_Avoid_: cancelled, interrupted (as an outcome), soft failure

**Interrupt**:
The operator action that requests an in-flight Prompt Run to stop; its terminal result is an Aborted outcome.
_Avoid_: cancel (as an action), kill

**Tool Pipeline**:
The five-stage execution sequence—validation, authorization, conservative scheduling, execution, and result normalization—applied to every tool call batch.
_Avoid_: Ad-hoc tool callback, unguarded parallel dispatch

**PolicyGate**:
The pre-execution authorization boundary in a session that classifies each tool invocation as allowed, requiring operator approval, or denied, suspending the active Prompt Run until an operator decision arrives or failing closed in non-interactive runs.
_Avoid_: Ad-hoc regex blocker, UI-only confirmation modal

**PtySessionManager**:
The session-lifetime manager of interactive terminal and background child processes that yields incremental output within bounded time budgets, retains long-running sessions across turns, and notifies the session when background work completes.
_Avoid_: Orphaned background shell, blocking subprocess wrapper

**WorkspaceSnapshotter**:
The shadow-index snapshot facility that captures and restores full workspace file trees at mutating checkpoints without altering the operator's repository staging index or commit history.
_Avoid_: Auto-commit stash, destructive git reset

**SymbolIndex**:
The structural code-intelligence index that extracts file outlines and named symbol definitions so the agent can navigate declarations and read targeted symbol bodies without loading whole source files.
_Avoid_: Whole-file text dump, external indexing daemon

**Tool Schema**:
The model-facing declaration of a tool's name, description, and argument shape, carried in every Inference Request; a built-in tool's schema is derived from its Wire Struct, and a remote server's is taken as received.
_Avoid_: Function signature, JSON blob, tool descriptor

**Tool Exposure**:
The visibility policy governing whether a registered tool is declared directly to the model, deferred until discovered via tool search, or hidden.
_Avoid_: Tool filter, MCP visibility

**Wire Struct**:
The single declarative source of an external boundary contract (such as a built-in tool's arguments, a configuration file, a machine protocol frame, or a session record), from which parsing, serialization, and schema validation derive without code generation.
_Avoid_: Hand-synced schema literal, argument DTO, dynamic JSON bag

**MCP Peer**:
The client half of one MCP server conversation — request identity, response matching, the initialize-then-discover sequence, and the handling of messages that break the protocol — written once and shared by every MCP transport.
_Avoid_: Transport wrapper, per-transport protocol copy, connection object

**Protocol Violation**:
A message from an MCP server that the JSON-RPC conversation cannot take as an answer, a request, or a notification: one that cannot be decoded, or a response that names no pending request.
_Avoid_: Malformed frame, transport error

**Violation Policy**:
How an MCP peer takes a Protocol Violation: end the whole conversation, or fail only the exchange the message belonged to.
_Avoid_: Error suppression, per-frame retry mode

**Recovery Policy**:
The structured decision rule in a Prompt Run that maps typed inference failures to backoff retries, automatic context compaction, or terminal errors without inspecting error text.
_Avoid_: Regex error matcher, adapter-level silent retry

**Conversation History**:
The in-memory branched tree of Conversation Records and active cursor for a session, distinct from its persistent storage encoding.
_Avoid_: SQLite table, JSONL file handle

**Session Store**:
The durable, transactional persistence store that commits branched Conversation Histories, active cursors, and full-text searchable session content across workspaces, with portable JSONL export and import.
_Avoid_: Caller-drained async channel, scattered SQL queries, per-session directory scan

**Session Command**:
An explicit intent submitted by a frontend to the Session Coordinator to mutate session state or start/cancel work.
_Avoid_: Direct state mutation, shared mutable pointer

**Steering Message**:
A user message submitted while a Prompt Run is active, injected after the current assistant response and all of its tool calls complete, before the next model request.
_Avoid_: Mid-stream injection, immediate interrupt

**Follow-Up Message**:
A user message submitted while a Prompt Run is active that is injected only when no tool work and no Steering Message remain, i.e. when the run would otherwise settle.
_Avoid_: Second prompt run, automatic restart

**Prompt Queue**:
The ordered, observable holding area for Steering and Follow-Up messages not yet injected into a Prompt Run; it survives an aborted run so a frontend can render and retrieve pending messages.
_Avoid_: Worker queue, thread mailbox

**Settled**:
The session state in which no Prompt Run is active and no queued message remains, as opposed to the end of one low-level run that may leave queued messages behind.
_Avoid_: Idle, finished flag

**Read Model**:
The complete, self-sufficient, frontend-independent projection of session state published as a Base snapshot followed by ordered Patches, including active tool and subagent execution progress.
_Avoid_: Multi-channel event stream, push-only tool delta

**SessionChannel**:
The transport-agnostic client boundary through which interactive and headless frontends observe the Read Model and submit Session Commands identically against either an in-process engine or a remote Workspace Daemon.
_Avoid_: Direct coordinator reference in UI, transport-specific TUI code

**ACP Server**:
The standard Agent Client Protocol JSON-RPC 2.0 endpoint that projects session lifecycle, streaming updates, permission requests, and history replay to external editors and orchestrators.
_Avoid_: Bespoke editor RPC dialect, UI-coupled adapter

**Workspace Daemon**:
The local Unix-domain socket host process that keeps a WorkspaceEngine alive across client disconnects so multiple terminal, CLI, and ACP clients can attach, detach, and reattach to live sessions without interrupting active work.
_Avoid_: Remote network server, mandatory background service
