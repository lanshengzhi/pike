# Pike

Pike is an autonomous coding-agent runtime for model-driven software engineering in a user's workspace. This context defines its core execution model, conversation and inference boundaries, verification loop, and interactive presentation surfaces.

## Language

### Architecture and Verification Loop

**Verification Loop**:
The closed-loop feedback cycle through which an agent edits, compiles, filters tests, and diagnoses failures with high signal-to-noise ratio.
_Avoid_: CI pipeline, parity gate, test suite

**Agentic Ergonomics**:
The degree to which a repository lets a coding agent with only general engineering priors and the repository's public docs and tools discover its contracts, make a local and controlled change, run targeted deterministic checks, and act on structured feedback within bounded time and context, without human navigation, translation, or rescue.
_Avoid_: agent-friendly, LLM-friendly, developer experience

**Spec Snapshot**:
A read-only copy of an upstream `pi` contract artifact pinned to an explicit release tag and commit in this repository so parity checks run offline and deterministically.
_Avoid_: vendored copy, reference dump, local checkout link

**Parity Manifest**:
An exhaustive partition of a Spec Snapshot into `supported`, `excluded`, and `deferred` entries that makes Pike's functional subset boundary explicit and fails closed on unclassified upstream changes.
_Avoid_: allowlist, feature matrix, skip list

**Headless Core**:
The conversation, tool orchestration, and session-state capability independent of any user interface or terminal presentation.
_Avoid_: UI-driven runtime, mixed controller-view engine, owner facade

**Fullscreen Mode**:
The default interactive terminal presentation mode using the alternate screen buffer with a scrollable transcript viewport, overlays, and exit transcript output.
_Avoid_: Alt-screen hack, fixed-viewport UI

**Main-Screen Mode**:
The interactive terminal presentation mode on the primary screen where finalized output flows into native terminal scrollback, with state-driven clear-and-replay on session switches, visibility toggles, and resize.
_Avoid_: Permanent immutable scrollback, append-only terminal

### Configuration, Trust, and Resources

**Agent Directory**:
The user-scoped configuration and state directory holding global settings, keybindings, themes, skills, prompt templates, MCP server declarations, project trust decisions, and saved sessions.
_Avoid_: XDG config dir, dotfile folder

**Context File**:
A Markdown instruction file discovered from the Agent Directory and workspace ancestor directories to guide the agent in the system prompt.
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
A domain fact recorded in an ongoing session history, including user prompts, assistant turns, tool executions, user shell executions, branch summaries, and compaction boundaries.
_Avoid_: Provider message, wire payload, raw JSON line

**Context Compiler**:
The stateless policy step that selects, orders, formats, and budgets a branch's Conversation Records into the model-visible window for a single inference call.
_Avoid_: Session store reader, provider serializer, history mutator

**Context Compaction**:
The replacement of an old model-visible prefix with a structured summary while retaining the recent suffix and its complete tool-call/tool-result pairs.
_Avoid_: History deletion, assistant-text copy

**Compaction Boundary**:
A Conversation Record that carries the replacement summary, the first-kept record identity, and the retained-suffix size so repeated compaction and resume rebuild the same model-visible context.
_Avoid_: Session reset, checkpoints directory

**Inference Request**:
The standardized, product-neutral model input consisting of system instructions, model messages, tool schemas, and sampling parameters sent to a Provider Adapter.
_Avoid_: Session history, conversation record variant

**Model Gateway**:
The service through which Pike accesses available models, with provider accounts, credentials, and routing managed outside Pike.
_Avoid_: Provider, model endpoint

**Model Catalog**:
The set of model identities and known capabilities available through the Model Gateway.
_Avoid_: Provider configuration, endpoint list

**Provider Adapter**:
Pike's inference boundary for streaming an Inference Request and emitting normalized events and terminal outcomes.
_Avoid_: Model Gateway, session manager

**Mock Adapter**:
The built-in deterministic Provider Adapter that replays recorded streams or scripted turns and errors without network access.
_Avoid_: External mock server, test-only stub

**Session Affinity**:
The association of inference requests with a session so that the Model Gateway can recognize turns belonging to that session.
_Avoid_: Session metadata, auth token

### Session Lifecycle and State Projection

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

**Tool Schema**:
The model-facing declaration of a tool's name, description, and argument shape, carried in every Inference Request; a built-in tool's schema is derived from its Wire Struct, and a remote server's is taken as received.
_Avoid_: Function signature, JSON blob, tool descriptor

**Tool Exposure**:
The visibility policy governing whether a registered tool is declared directly to the model, callable only through Codemode, deferred until discovered via tool search, or hidden.
_Avoid_: Tool filter, MCP visibility

**Wire Struct**:
The single declarative source of an external boundary contract (such as a built-in tool's arguments, a configuration file, a machine protocol frame, or a session record), from which parsing, serialization, and schema or parity verification derive without code generation.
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

**Journal Writer**:
The single-ordered persistence sink that commits Conversation Records and session metadata to durable storage.
_Avoid_: Caller-drained async channel, scattered SQL queries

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
The complete, self-sufficient, frontend-independent projection of session state published as a Base snapshot followed by ordered Patches, including active tool execution progress.
_Avoid_: Multi-channel event stream, push-only tool delta
