# Pike

Pike is an autonomous coding-agent runtime for model-driven software engineering in a user's workspace. Domain concepts and canonical names only; implementation details live in source code.

## Language

### Architecture, Execution, and Presentation

**Headless Core**:
The conversation, tool orchestration, and session-state capability independent of any user interface or terminal presentation.
_Avoid_: UI-driven runtime, mixed controller-view engine, owner facade

**Offload Pool**:
The bounded background execution facility that runs isolated, pure-value computations off the main event reactor and delivers their results back onto the reactor turn.
_Avoid_: shared-state thread pool, ad-hoc worker thread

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

**Lifecycle Hook**:
An out-of-process, non-interactive command configured at user or **Project Trust**-gated project scope that observes or intercepts **Headless Core** lifecycle events without mutating **Session Genesis** or letting project-scoped rules relax **Execution Policy**.
_Avoid_: callback hook, plugin, extension script, tool hook

### Conversation, Context, and Inference

**Conversation Record**:
A domain fact recorded in an ongoing session history, including session genesis, runtime context deltas, context handoffs, user prompts, assistant turns, tool executions, user shell executions, branch summaries, branch heads, and compaction boundaries.
_Avoid_: Provider message, wire payload, raw JSON line

**Prompt Prefix**:
The cacheable context the model already holds on the active branch: system prompt sections, **Tool Selection** declarations, and which skills it may use. **Session Genesis** starts it and later **Runtime Context Deltas** update it. The uncached workspace suffix lives outside it.
_Avoid_: Prompt cache, system message

**Session Genesis**:
The first **Conversation Record** that captures the branch’s original structured system prompt sections (or opaque custom prompt), tool declarations, and initial disabled skills. Later **Runtime Context Deltas** leave this record unchanged. The uncached workspace suffix lives outside it.
_Avoid_: Mutable system message, retroactive header edit

**Runtime Context Delta**:
An append-only Conversation Record capturing mid-session structured **Prompt Prefix** transitions (updated or removed system prompt sections, **Tool Selection Deltas**, and disabled-skill changes) or external reminders (such as **Lifecycle Hook** context) at the message tail without mutating frozen **Session Genesis**. Per-session uncached suffix context (such as working directory and workspace folders) is instead fixed at session start outside the frozen **Session Genesis** prefix.
_Avoid_: Retroactive system rewrite, in-place history edit

**Context Compiler**:
The stateless policy step that selects, orders, formats, and plans cache breakpoints across a branch's Conversation Records into the strictly append-only model-visible window for a single inference call.
_Avoid_: Session store reader, provider serializer, history mutator

**Context Compaction**:
The replacement of an old model-visible prefix with a structured summary while retaining the recent suffix and its complete tool-call/tool-result pairs.
_Avoid_: History deletion, assistant-text copy

**Compaction Boundary**:
A Conversation Record that carries the replacement summary and the first-kept record identity so repeated compaction and resume rebuild the same **Active Window**.
_Avoid_: Session reset, checkpoints directory

**Active Window**:
The part of the active branch the model still sees: the latest **Compaction Boundary**'s summary, the records it kept, and everything after it. Without a boundary, the whole branch.
_Avoid_: Context entries, active transcript, kept span

**Context Handoff**:
An atomic **Conversation Record** injected by an **External Host** carrying prior cross-session or cross-runtime conversation history and framing context, compiled by the **Context Compiler** into multi-turn model messages after frozen **Session Genesis** without polluting the operator's first prompt.
_Avoid_: Inline prompt prefix, synthetic assistant turn, raw transcript dump

**Inference Request**:
The standardized, product-neutral model input consisting of system instructions, model messages, tool schemas, sampling parameters, session identity, and Cache Plan sent to a Provider Adapter.
_Avoid_: Session history, conversation record variant

**Cache Plan**:
The explicit prompt-caching policy on an Inference Request specifying cache retention lifetime, stable prefix breakpoints across directory-independent system instructions, tool declarations, and conversation messages, and the resolved Cache Routing Key. Per-run system suffix context follows the cacheable system prefix and is excluded from prefix routing.
_Avoid_: Implicit provider heuristic, scattered cache flags

**Cache Routing Key**:
The deterministic sticky-routing identifier carried on a Cache Plan to align upstream KV-cache replica routing. Scoped per provider route as prefix-shared (reusing cold-start KV cache across fresh sessions and equivalent working directories with identical system instructions and tool declarations in the cacheable prefix), session-isolated (partitioned per session), or disabled (omitted).
_Avoid_: Hardcoded endpoint URL checks, adapter-side session-id fallback

**Model Runtime**:
The single concrete runtime module that owns provider configuration, `Provider Credential Store` resolution, live onboarding probes, `Model Catalog` lifecycle, stream idle-timeout enforcement, and direct inference dispatch across headless CLI, live sessions, and offline mock runs.
_Avoid_: Provider manager, Model Router (as a separate public module), duplicated config bridge, frontend router wrapper

**Model Catalog**:
The runtime's resolved set of available model identities and capability metadata for active provider routes, assembled inside the Model Runtime from operator declarations, cached and live provider discovery, and family heuristics with explicit provenance and unknown-value semantics.
_Avoid_: Built-in model table, provider configuration, endpoint list

**Provider Preset**:
A built-in protocol and default-endpoint template for a well-known model vendor that stays inactive until the operator supplies credentials or configures it explicitly.
_Avoid_: Built-in provider route, always-on provider

**Provider Credential Store**:
The private, mode-restricted local store holding operator-supplied provider API keys and gateway tokens separately from shareable configuration files, consulted after an inline key and before environment variables.
_Avoid_: Inline config secret, shell-only auth

**Metadata Provenance**:
The recorded origin of a Model Catalog entry's capabilities and limits — declared by the operator, discovered live, loaded from local cache, inferred by model-family heuristic, or explicitly unknown.
_Avoid_: Confidence score, implicit fallback

**Provider Adapter**:
The internal pure-streaming wire-protocol seam inside the Model Runtime (implemented by each native protocol and the internal Mock Adapter) that streams an Inference Request and emits normalized events and a terminal outcome without carrying catalog or selection state.
_Avoid_: External proxy daemon, session manager, catalog-bearing adapter, coding-agent provider

**Mock Adapter**:
The built-in deterministic internal Provider Adapter mounted via `Model Runtime`'s mock factory to replay recorded streams or scripted turns and errors without network access.
_Avoid_: External mock server, test-only stub, outer virtual test double

**Session Affinity**:
The association of inference requests with a session identity for correlation and, when a provider route selects session-scoped cache routing, per-session upstream prompt-cache isolation.
_Avoid_: Session metadata, auth token

### Session Lifecycle and Queuing

**Session Coordinator**:
The session-lifetime owner responsible for command admission, active branch selection, activity serialization, and coordinated history commits.
_Avoid_: UI controller

**Session Settings**:
The values in effect for one session's active model, thinking level, prompt-cache policy, automatic compaction, automatic retry, and queue delivery, each resolved from what the user chose for this session, the active branch's history, and `config.json`. The **Read Model** shows exactly the values that inference uses.
_Avoid_: Runtime config, user settings (the `config.json` file), Execution Policy

**Prompt Run**:
The single-request lifecycle object governing one admitted user prompt from initial model streaming through tool batches, structured recovery, queued message injection, and terminal completion, anchored by a durable identity for **External Host** turn correlation, rollback, and fork boundaries.
_Avoid_: raw agent loop, Turn Engine, provider turn

**Aborted**:
The terminal outcome of a Prompt Run that ended because the operator interrupted it — distinct from Error, which reports a failure. An aborted run is not a failure.
_Avoid_: cancelled, interrupted (as an outcome), soft failure

**Interrupt**:
The operator action that requests an in-flight Prompt Run to stop; its terminal result is an Aborted outcome.
_Avoid_: cancel (as an action), kill

**Recovery Policy**:
The structured decision rule in a Prompt Run that maps typed inference failures to backoff retries, automatic context compaction, or terminal errors without inspecting error text.
_Avoid_: Regex error matcher, adapter-level silent retry

**Steering Message**:
A user message submitted while a Prompt Run is active, injected after the current assistant response and all of its tool calls complete, before the next model request.
_Avoid_: Mid-stream injection, immediate interrupt

**Follow-Up Message**:
A user message submitted while a Prompt Run is active that is injected only when no tool work and no Steering Message remain, i.e. when the run would otherwise settle.
_Avoid_: Second prompt run, automatic restart

**Prompt Queue**:
The ordered, observable holding area for Steering and Follow-Up messages not yet injected into a Prompt Run; it survives an aborted run so a frontend can render and retrieve pending messages. After an interrupt or a failed run it waits until the operator submits a prompt again; no other activity releases it.
_Avoid_: Worker queue, thread mailbox

**Settled**:
The session state in which no Prompt Run is active and no queued message remains, keeping interactive input unlocked; distinct from the end of one low-level run that may leave queued messages behind.
_Avoid_: Idle, finished flag, fully drained

**Interaction Request**:
A cancelable question from **Headless Core** to the operator, projected in the **Read Model**, whose asker waits for a structured response (via an interactive frontend or an **External Host**). A **Tool Approval** pauses its **Prompt Run**; an MCP server may ask at any time, even while the session is idle. One is open at a time, until it is answered or taken back.
_Avoid_: user prompt, callback hook, extension UI event

### Tools and MCP

**Tool Pipeline**:
The ordered validation, path-resolution, scheduling, execution, and result-normalization sequence applied identically to every tool call, whether issued directly, through `tool_call`, or nested inside **Script Execution**.
_Avoid_: Ad-hoc tool callback, unguarded parallel dispatch

**Execution Policy**:
The session-scoped authorization rule governing whether each **Tool Pipeline** call (including nested calls inside **Script Execution**) runs automatically, requires **Tool Approval**, or is denied — strictly distinct from startup **Project Trust**.
_Avoid_: RuntimeMode, permission mode, workspace sandbox, Project Trust

**Tool Approval**:
An **Interaction Request** raised by the **Tool Pipeline** before executing a direct or nested **Script Execution** tool call so the operator or an **External Host** can allow or deny that action.
_Avoid_: Project Trust, workspace trust, sandbox prompt

**Read Projection**:
The literal, raw un-prefixed text page (without per-line `N→` prefixes or redundant headers on full reads, plus optional truncated symbol jump-maps and continuation footers), directory listing, or validated image produced by a single `read` invocation alongside its structured file metadata and continuation coordinates.
_Avoid_: Read Model, file dump, cached snippet

**Read Budget**:
The coordinated line, character, estimated-token, and per-line soft-cap bounds governing how much literal content a single Read Projection may emit.
_Avoid_: byte cap, hard truncation limit

**Read Cursor**:
The 1-based `offset` coordinate (positive line or directory entry number, or negative line count from EOF for files) identifying where a Read Projection starts or resumes after a Page Stop.
_Avoid_: file offset, seek pointer

**Page Stop**:
The closed terminal outcome of a single paginated Read Projection carrying any continuation Read Cursor, kept distinct from assistant-turn `stop_reason`.
_Avoid_: stop_reason, truncation flag

**Read Path Recovery**:
The bounded single-directory lookup performed when a `read` target is not found: silently opening a unique canonical look-alike regular-file sibling in the same directory, or enriching the `NotFound` error with up to three ranked sibling suggestions.
_Avoid_: fuzzy file opener, blind glob fallback

**File Identity**:
The filesystem metadata fingerprint attached to a Read Projection to detect concurrent external edits without re-reading file contents.
_Avoid_: file handle, content hash, inode cache

**Fuzzy Match**:
The second-chance text match used when an edit target is not present verbatim, folding minor typographic and whitespace differences while preserving untouched bytes on surrounding lines.
_Avoid_: Approximate match, regex replace, best-effort patch

**Command Execution**:
A single stateless, process-group-isolated shell invocation and its deterministic terminal outcome, sanitized bounded output projection, and body-free structured metadata, using a synchronous `{ command, timeout? }` contract with no default timeout.
_Avoid_: persistent shell session, raw subprocess wrapper, detached background job

**Execution Stop**:
The closed terminal outcome of a single Command Execution, kept distinct from assistant-turn `stop_reason` and Page Stop.
_Avoid_: stop_reason, raw exit status

**Orphaned Pipe**:
The condition in which a Command Execution's shell process has exited while descendant processes still hold inherited output descriptors open past the post-exit drain window, resolved by terminating surviving process-group members and disclosing the shell's exit status.
_Avoid_: zombie hang, lingering pipe timeout

**Output Spill**:
The single-owner, session-scoped sanitized UTF-8 log file streamed directly to disk when a Command Execution or Script Execution overflows its inline budget, atomically compacted via a sibling file above its watermark without killing the run for `read` continuation.
_Avoid_: double spillover, leaked temporary log, in-memory tail ring

**Script Execution**:
A single stateless, process-isolated `codemode` sandbox invocation that orchestrates existing Tool Pipeline tools without direct filesystem, network, timer, or host-state access, returning a bounded output projection and body-free structured metadata.
_Avoid_: embedded plugin VM, persistent script session, raw eval call

**Script Stop**:
The closed terminal outcome of a single Script Execution, kept distinct from assistant-turn `stop_reason`, Page Stop, and Execution Stop.
_Avoid_: stop_reason, execution_stop, generic script failure

**Script Store**:
The branch-scoped key-value JSON state persisted as **Conversation Records** across **Script Executions**, committed only when a run ends in `completed` and reconstructed along the active branch from its root.
_Avoid_: VM heap state, global cache, temp file store

**Tool Schema**:
The model-facing declaration of a tool's name, description, and input shape (either a JSON schema derived from a **Wire Struct** or received from a remote server, or a grammar-constrained freeform input for supported **Provider Adapters**), carried in every **Inference Request**.
_Avoid_: Function signature, JSON blob, tool descriptor

**Registered Tool**:
A tool known to the **Tool Pipeline**. Registration alone implies neither activation nor callability.
_Avoid_: Enabled tool, active tool as a synonym for registered

**Tool Selection**:
The rules that determine which tools the **Tool Pipeline** retains, activates, and makes callable on each route under the current **Tool Exposure**. Automatic and manual activation respect explicit exclusions, preserve the relative order of tools that remain active, and append newly active tools.
_Avoid_: Tool Exposure, Execution Policy

**Active Tool**:
A **Registered Tool** selected for the current model-facing tool set. An active tool can remain callable through **Script Execution** when its direct declaration is suppressed, and changes to the active set leave frozen **Session Genesis** declarations intact.
_Avoid_: Registered tool as a synonym for active, frozen declaration

**Declared Tool**:
A tool whose **Tool Schema** the model received for a specific **Inference Request**, either in the initial list or through an update. A direct call must match a declaration from that request and remain eligible at execution time.
_Avoid_: Registered tool, active tool as a synonym for declared

**Tool Selection Delta**:
The part of a **Runtime Context Delta** recording added or revised **Tool Schemas**, removed names, ordered active names, and promoted names. Replaying the deltas on the active branch recovers its selection across compaction, resume and fork.
_Avoid_: Separate record, tool result

**Callable Tool**:
A **Registered Tool** available on a particular route under **Tool Selection** and **Tool Exposure**. Each invocation remains subject to **Execution Policy** and may require **Tool Approval**.
_Avoid_: Approved tool, active tool as a synonym for callable

**Tool Exposure**:
The visibility policy governing whether a **Registered Tool** is eligible for direct declaration (`direct`), restricted to direct model calls (`model-only`), exposed indirectly (`deferred` or `codemode`), or hidden. Both indirect modes allow **Script Execution**. Discovery through `tool_search` or explicit activation can promote either mode for declaration on the next request, subject to **Tool Selection**.
_Avoid_: Tool filter, MCP visibility

**Wire Struct**:
The single declarative source of an external boundary contract (such as a built-in tool's arguments, a configuration file, a machine protocol frame, or a session record), from which parsing, serialization, and schema validation derive without code generation.
_Avoid_: Hand-synced schema literal, argument DTO, dynamic JSON bag

**MCP Peer**:
The client half of one MCP server conversation — request identity, response matching, the initialize-then-discover sequence, and the handling of messages that break the protocol — written once and shared by every MCP transport.
_Avoid_: Transport wrapper, per-transport protocol copy, connection object

**Protocol Violation**:
A message from an MCP server that the conversation cannot take as an answer, a request, or a notification: one that cannot be decoded, or a response that names no pending request.
_Avoid_: Malformed frame, transport error

**Violation Policy**:
How an MCP Peer takes a Protocol Violation: end the whole conversation, or fail only the exchange the message belonged to.
_Avoid_: Error suppression, per-frame retry mode

### Persistence, Projection, and Hosting

**Conversation History**:
The in-memory branched tree of Conversation Records and active cursor for a session, distinct from its persistent storage encoding.
_Avoid_: Database table, log file handle

**Branch Head**:
An append-only **Conversation Record** in the **Session Store** recording the active branch cursor so in-place branch switches and rollbacks survive reload and eviction without creating separate session files.
_Avoid_: File fork, destructive truncation, implicit EOF leaf

**Session Store**:
The append-only JSONL persistence store that commits branched Conversation Histories per workspace and supports session discovery, search, rename, delete, fork, clone, and portable export/import.
_Avoid_: Caller-drained async channel, scattered queries, embedded SQL database

**Session Locator**:
The canonical `.jsonl` file path identifying a persisted session across workspaces and session directories.
_Avoid_: Raw database filename, synthetic hash locator

**Media Blob Store**:
The content-addressed local binary store that deduplicates and persists operator-attached image and document bytes separately from the **Session Store** so **Conversation Records** and **Read Model** projections carry only lightweight media references.
_Avoid_: Inline base64 journal, attachment cache, temp upload folder

**Session Command**:
An explicit intent submitted by a frontend to the Session Coordinator to mutate session state or start/cancel work.
_Avoid_: Direct state mutation, shared mutable pointer

**Read Model**:
The complete, self-sufficient, frontend-independent projection of session state, including active tool execution progress, that allows any client to reconstruct current state deterministically.
_Avoid_: Multi-channel event stream, push-only tool delta

**Session Activity**:
The one thing a session is doing right now: waiting for the operator, retrying, compacting, summarizing a branch, running, running a `!` command, or nothing. An open **Interaction Request** outranks all work; an MCP server waiting for authorization counts only when nothing else goes on. Every status indicator of a frontend shows the same one.
_Avoid_: Spinner state, busy flag, run status

**Session Channel**:
The single in-process frontend seam owning the session runtime lifecycle through which built-in interactive frontends and the **Host Protocol** endpoint observe the **Read Model**, submit **Session Commands**, and manage active model selection.
_Avoid_: Direct coordinator reference in UI, duplicated client facade, Session Transport

**Session Spec**:
The single strongly-typed, pure-data session configuration and declarative **Wire Struct** shared across `SessionChannel::Open`, CLI `--daemon`, `--mode host`, and **Resident Daemon** session RPCs (`daemon_attach`, `daemon_run`, `daemon_open_session`), separating immutable creation settings from hot-swappable keyed reuse overrides.
_Avoid_: SessionCreationProfile, parallel options DTO, flat daemon shorthand fields

**External Host**:
An out-of-process embedding application (such as a desktop workbench, IDE, or orchestrator) that drives Pike's **Headless Core** over the **Host Protocol**, presents the **Read Model**, and mediates operator responses to **Interaction Requests**.
_Avoid_: Provider, agent provider, provider host, agent client, bare Host

**Host Protocol**:
The out-of-process, transport-agnostic bidirectional protocol connecting an **External Host** to a **Session Channel** (directly or through a **Resident Daemon**) to exchange **Session Commands**, **Read Model** projections, and **Interaction Requests**.
_Avoid_: RPC mode, provider API, agent protocol, Session Channel

**Resident Daemon**:
A long-lived local process that keeps multiple **Session Channels** warm across separate headless invocations.
_Avoid_: background server, sidecar, daemon proxy

**Resident Session**:
A **Session Channel** hosted inside a **Resident Daemon** with single-client exclusive attachment, either keyed (retained across invocations until closed or evicted while **Settled** and detached) or ephemeral (scoped to one invocation and reaped on completion or client disconnect).
_Avoid_: cached session, warm worker, daemon slot

**Daemon Routing**:
The client-side policy deciding whether a headless invocation connects to an already-running **Resident Daemon** or runs in-process, never spawning an implicit background daemon.
_Avoid_: auto-daemon, transparent proxy, daemon autostart

**Terminal Port**:
The single terminal and OS host seam beneath an interactive TUI session—shared by the live TTY runtime and virtual test terminals—that emits rendered terminal bytes, reports dimensions, and delegates host OS interactions without exposing POSIX TTY mechanics.
_Avoid_: Direct TTY handle, UI test hook, renderer callback bag, duplicate TerminalHost

### Repository Engineering

**Agentic Ergonomics**:
The repository engineering standard measuring how reliably a coding agent can discover contracts, make local changes, run targeted deterministic checks, and act on high-SNR feedback without human rescue.
_Avoid_: agent-friendly, LLM-friendly, developer experience

**Verification Loop**:
The closed-loop feedback cycle through which an agent edits, compiles, filters tests, and diagnoses failures with high signal-to-noise ratio.
_Avoid_: CI pipeline, parity gate, test suite
