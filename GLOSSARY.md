# Pike

Pike is a terminal coding agent for Linux. People, shell scripts and applications can use it to work in a software project.

## Language

### Execution

**Invocation**:
One call to Pike, whether to run the **Agent**, use **Generate**, query state or perform a management operation. The interface and output format are separate choices.
_Avoid_: Prompt Run, model request

**Agent**:
The part of Pike that works through a task in a **Session**, using model responses and tools to decide what to do next. The caller defines the task.
_Avoid_: Message role, terminal interface

**Generate**:
An operation that returns a text or structured result without keeping a conversation for later use. It can use direct inference or a temporary **Session** for read-only investigation.
_Avoid_: Output format, Prompt Run

**Structured Result**:
The single JSON value produced by a **Generate** call that requests an output schema, returned only on normal completion and with only JSON whitespace around the value. Pike checks JSON syntax and returns that value; the caller validates schema conformance. It is separate from the output envelope of the **Generate** response, which can itself be JSON while model text is ordinary prose.
_Avoid_: Output format, extracted JSON

**Headless Core**:
The conversation, tool orchestration and session management that Pike provides independently of any user interface.
_Avoid_: Terminal interface, host application

**Session**:
A conversation with its own identity, **Conversation History** and live state while open. Reopening a saved **Session** restores its history, while resuming generation starts a fresh **Prompt Run** without adding a new user prompt.
_Avoid_: Invocation, connection

**Prompt Run**:
One unit of **Agent** work begun by a prompt or by resuming generation, potentially spanning several **Inference Requests** and **Tool Calls**. The run has its own outcome, distinct from a response’s finish reason and the Pike process’s exit status.
_Avoid_: Turn, model round trip

**Turn ID**:
The identity of one **Prompt Run**, shared by the records it commits. Several user messages can belong to the same run.
_Avoid_: Queued message identifier, Entry ID

**Interrupt**:
An operator request to stop work in progress. An **Interrupt** can also request that Pike clear the **Prompt Queue**.
_Avoid_: Kill, Aborted

**Aborted**:
The outcome of a **Prompt Run** that ended by interruption. Pike distinguishes it from a run that failed with an error.
_Avoid_: Cancelled, soft failure

**Truncated**:
The outcome of a **Prompt Run** that reached the model's output limit. Pike retains the partial reply and usage, skips tool execution and holds queued input.
_Avoid_: Completed, overflow

**Recovery Policy**:
The rules for deciding whether an inference failure warrants a retry, **Context Compaction** or an end to the **Prompt Run**.
_Avoid_: Provider retry, error message matching

### Session Lifecycle and Queuing

**Session Coordinator**:
The authority within a live **Session** that admits commands, coordinates work, selects the active branch and commits changes to **Conversation History**.
_Avoid_: UI controller

**Session Settings**:
The effective choices for a **Session**, resolved from operator preferences, branch history, configuration and available capabilities. The **Read Model** shows the values Pike uses, which may differ from the values requested.
_Avoid_: Configuration file, Execution Policy

**Steering Message**:
Input intended to guide an active **Prompt Run** after the current assistant response and its tool work finish, before the next **Inference Request**.
_Avoid_: Interrupt, immediate injection

**Follow-Up Message**:
Input that an active **Prompt Run** takes up when it would otherwise finish and no tool work or **Steering Message** remains. Delivery continues the same run.
_Avoid_: Separate Prompt Run, automatic restart

**Prompt Queue**:
The ordered set of **Steering Messages** and **Follow-Up Messages** awaiting delivery in a live **Session**. Each queued message has its own identity, and the operator can explicitly clear the queue.
_Avoid_: Conversation History, worker queue

**Held Input**:
Input that remains in the **Prompt Queue** after an interruption or failure without automatically starting another **Prompt Run**. Submitting a prompt can release it for delivery.
_Avoid_: Discarded input, committed prompt

**Idle**:
The state of an open **Session** with no active **Prompt Run**. The **Prompt Queue** can still contain messages.
_Avoid_: Settled

**Settled**:
The condition that no **Prompt Run** is active and the **Prompt Queue** is empty.
_Avoid_: Idle, end of a single run

**Interaction Request**:
A question from the **Headless Core** that awaits a response from the operator or an **External Host**. A **Tool Approval** can pause a **Prompt Run**, while an MCP server can ask a question even when the **Session** is **Idle**.
_Avoid_: User prompt, Lifecycle Hook

### Configuration, Trust and Resources

**Context File**:
A Markdown file whose instructions Pike includes in the system prompt for a user or workspace.
_Avoid_: Prompt Template, configuration file

**Project Trust**:
The operator’s decision about whether Pike may load project-local configuration and resources from a workspace.
_Avoid_: Workspace sandbox, Tool Approval

**Skill**:
A named set of instructions and optional supporting files that the operator or model can invoke when available to them.
_Avoid_: Plugin, extension module

**Prompt Template**:
A reusable prompt that expands with the arguments supplied to its slash command.
_Avoid_: Skill, canned message

**Lifecycle Hook**:
An external command that observes or intervenes in a session event. Project hooks require **Project Trust** and can only tighten **Execution Policy**.
_Avoid_: Plugin, tool callback

### History and Persistence

**Conversation Record**:
One fact in a **Session**’s history, such as a submitted prompt, an assistant response or a branch change. Some records describe state that the model never sees.
_Avoid_: Model message, storage line

**Conversation History**:
The tree of **Conversation Records** in a **Session**, together with the cursor that selects the active branch. A copy of the history conveys no live **Session Grants**.
_Avoid_: Transcript, Active Window

**Session ID**:
The identity of a **Session** across openings, independent of its storage location.
_Avoid_: Session Locator, daemon key

**Session Locator**:
The path by which Pike can find a persisted **Session**.
_Avoid_: Session ID, workspace root

**Entry ID**:
The identity of one **Conversation Record** within a **Session**.
_Avoid_: Turn ID, line number

**Branch Head**:
A **Conversation Record** that preserves a change of the active cursor, including a return to the start of the branch. Earlier branches remain in **Conversation History**.
_Avoid_: Last record, destructive rollback

**Session Store**:
The repository of saved **Sessions** and their branched **Conversation Histories**.
_Avoid_: Active branch, in-memory transcript

**Fork**:
A new **Session** with its own **Session ID** and the ancestry leading to a selected point in the source history.
_Avoid_: Clone, branch switch

**Clone**:
A new **Session** with its own **Session ID** and a copy of the entire **Conversation History**, including the active cursor.
_Avoid_: Fork, branch switch

**Import**:
The creation of a local **Session** from externally supplied session data.
_Avoid_: Context Handoff, resume

### Context and Media

**Session Genesis**:
The immutable **Conversation Record** of a branch’s initial system instructions, tool declarations and **Skill** visibility.
_Avoid_: Mutable system message, current settings

**Runtime Context Delta**:
A **Conversation Record** that adds context to a branch without changing **Session Genesis**. It can record a change to the **Prompt Prefix** or a reminder such as context from a **Lifecycle Hook**.
_Avoid_: History rewrite, replacement system prompt

**Prompt Prefix**:
The effective system instructions, tool declarations and **Skill** visibility derived from **Session Genesis** and subsequent **Runtime Context Deltas**, excluding the workspace suffix. Stable ordering helps cache reuse but provides no evidence of what a provider has cached.
_Avoid_: Prompt cache, entire Inference Request

**Active Window**:
The part of the active branch available for context compilation. It covers the whole branch until **Context Compaction**, then the latest summary, the records retained with it and subsequent records.
_Avoid_: Conversation History, literal model input

**Context Compiler**:
The part of Pike that selects and arranges context for one **Inference Request** from the **Prompt Prefix**, workspace context and **Active Window**.
_Avoid_: Session Store, Provider Adapter

**Context Compaction**:
The replacement of older context with a summary while keeping the current task, unanswered inputs, recent exchanges and the results of retained **Tool Calls**. The original records remain in **Conversation History**.
_Avoid_: History deletion, session reset

**Compaction Boundary**:
The **Conversation Record** that supplies a compaction summary and identifies where the retained part of the **Active Window** begins.
_Avoid_: Branch Head, checkpoint

**Context Handoff**:
A single **Conversation Record** carrying prior dialogue and framing context supplied by an **External Host**. The **Context Compiler** can present that dialogue as several messages without attributing it to native **Prompt Runs**.
_Avoid_: Import, first user prompt

**Attachment**:
An item supplied with a prompt or **Generate** request for use as **Media**.
_Avoid_: Media Reference, tool output

**Media**:
The image or document content of an **Attachment**. Pike can combine identical **Attachments** within one submission.
_Avoid_: Filename, Media Reference

**Media Reference**:
A description of **Media** that lets Pike retrieve the content separately from the **Conversation Record** that refers to it.
_Avoid_: Inline content, original file path

**Media Blob Store**:
The shared local store in which identical **Media** can share one saved copy across **Sessions**.
_Avoid_: Session Store, temporary upload folder

### Model Access and Inference

**Inference Request**:
The model input and generation instructions Pike prepares for a call through a **Provider Adapter**. A request describes what Pike asks for, while an attempt to send it can end without confirmation of delivery.
_Avoid_: Conversation History, Prompt Run

**Cache Plan**:
The prompt caching preferences for an **Inference Request**, including the parts eligible for reuse and any **Cache Routing Key**.
_Avoid_: Cache hit, reported cache usage

**Cache Routing Key**:
A hint to a provider to route related **Inference Requests** together for possible cache reuse. Its scope can follow a shared prefix or a single **Session**.
_Avoid_: Cache guarantee, credential

**Session Affinity**:
The association of related **Inference Requests** with a **Session** for correlation and, where supported, a routing hint.
_Avoid_: Authentication, guaranteed cache reuse

**Model Runtime**:
The part of Pike that resolves provider access, maintains the **Model Catalog** and dispatches **Inference Requests**.
_Avoid_: Provider Adapter, frontend model picker

**Gateway**:
An external service that accepts model requests and routes them to upstream models. Pike can use a gateway or connect directly to a provider.
_Avoid_: Model Runtime, External Host

**Model ID**:
The identifier of a model on a provider route. The same identifier can occur on several routes.
_Avoid_: Display name, provider name

**Model Discovery**:
Learning which models and capabilities a provider advertises. A listing alone establishes neither selection nor permission to use a model.
_Avoid_: Model Selection, access check

**Model Catalog**:
Pike’s view of known models and their capabilities, drawn from configuration, live or cached **Model Discovery** and estimates based on model families.
_Avoid_: Enabled models, endpoint list

**Metadata Provenance**:
The origin of information about a model in the **Model Catalog**. Different capabilities and limits can have different sources or an unknown origin.
_Avoid_: Confidence score, implicit fallback

**Model Selection**:
The choice of a model and provider route for inference.
_Avoid_: Model Discovery, permission to use a model

**Provider Preset**:
A built-in starting configuration for a known provider that the operator can activate.
_Avoid_: Active route, account

**Provider Credential Store**:
The private local store for provider credentials kept separately from shareable configuration.
_Avoid_: Environment variable, provider configuration

**Provider Adapter**:
The part of the **Model Runtime** that translates an **Inference Request** into a provider’s protocol and interprets the response stream.
_Avoid_: Gateway, session manager

**Mock Adapter**:
A deterministic **Provider Adapter** that supplies scripted or recorded responses and errors offline.
_Avoid_: External mock server, live provider

**Usage**:
Token counts and any associated costs recorded for inference, including reported cache reads and writes. A **Prompt Run** can accumulate usage over many calls.
_Avoid_: Context Occupancy, spending limit

**Reported Cost**:
The amount a provider reports for inference, which can be zero. Pike distinguishes it from an estimate based on **Model Catalog** pricing.
_Avoid_: Estimated cost, list price

**Context Occupancy**:
The amount of the model’s context window in use, based on the latest applicable assistant response. **Usage** totals can span many such responses.
_Avoid_: Cumulative token count, billed total

### Tools and Authorization

**Tool Call**:
A request to use a named tool with particular arguments. Pike can decline the call before **Tool Execution** begins.
_Avoid_: Tool result, Tool Execution

**Tool Execution**:
The work a tool performs in response to a **Tool Call**. Changes it makes can persist even if the operation fails or its output is withheld.
_Avoid_: Tool Call, visible output

**Tool Pipeline**:
The shared process for evaluating and carrying out **Tool Calls**, whether direct, deferred or nested in **Script Execution**.
_Avoid_: Tool registry, tool callback

**Execution Policy**:
The rules that determine whether a proposed operation is allowed, requires **Tool Approval** or is denied.
_Avoid_: Project Trust, workspace sandbox

**Tool Approval**:
An **Interaction Request** for a decision on a proposed operation under **Execution Policy**.
_Avoid_: Project Trust, tool activation

**Session Grant**:
Permission granted through **Tool Approval** for a specific scope of subsequent operations in the live **Session**. It expires when the session ends or its **Execution Policy** changes.
_Avoid_: Permanent permission, Project Trust

**Tool Schema**:
The model-facing description of a tool and the input it accepts.
_Avoid_: Tool implementation, function signature

**Registered Tool**:
A tool known to the **Tool Pipeline**. Registration alone establishes neither activation nor callability.
_Avoid_: Enabled tool, Active Tool

**Tool Selection**:
The rules that determine which **Registered Tools** Pike retains and activates and which routes can use them under **Tool Exposure**.
_Avoid_: Tool Exposure, Execution Policy

**Active Tool**:
A **Registered Tool** selected for the current model-facing set. Its direct declaration can be suppressed while it remains available through **Script Execution**.
_Avoid_: Registered Tool, Declared Tool

**Declared Tool**:
A tool whose **Tool Schema** Pike includes in a particular **Inference Request**, initially or through an update. A direct call also requires the tool to remain callable when Pike handles the call.
_Avoid_: Active Tool, approved tool

**Tool Selection Delta**:
The part of a **Runtime Context Delta** that records changes in tool declarations, activation and promotion on a branch.
_Avoid_: Separate record, tool result

**Callable Tool**:
A **Registered Tool** eligible for a particular route under **Tool Selection** and **Tool Exposure**. Each call still requires authorization under **Execution Policy**.
_Avoid_: Approved tool, Active Tool

**Tool Exposure**:
The policy governing how a tool can be presented to the model and reached through direct calls, discovery or **Script Execution**.
_Avoid_: Tool Selection, Tool Approval

### Reading, Editing and Execution

**Read Projection**:
The page of text, directory entries or image returned by a read, together with any information needed to continue.
_Avoid_: Read Model, cached snippet

**Read Budget**:
The limits on how much content a single **Read Projection** can include.
_Avoid_: File size limit, byte count

**Read Cursor**:
The position in a file or directory at which a **Read Projection** starts or resumes.
_Avoid_: Byte offset, branch cursor

**Read Path Recovery**:
The fallback when a read misses its target. Pike can open a uniquely matching sibling file or suggest likely alternatives in the same directory.
_Avoid_: Recursive search, blind glob fallback

**File Version**:
The device, inode, size, modification time (mtime) and status change time (ctime) of a file at authorization. Pike compares these attributes before **Atomic Replacement**. A missing target authorizes creation only.
_Avoid_: Read snapshot, File Identity

**File Identity**:
The observed filesystem attributes Pike uses to detect changes to a file between a read or write and a later edit.
_Avoid_: File handle, content hash

**Fuzzy Match**:
A fallback match for an edit when the target text differs only in minor typography or whitespace.
_Avoid_: Regex replacement, best-effort patch

**Atomic Replacement**:
Publishing a staged workspace file by an atomic rename, which is the cancellation boundary for workspace writes. Before it, cancellation cleans up staging and reports `definitely_no_effect`; after it, the write reports `took_effect`; a filesystem that stays stuck past the bounded wait reports `unknown`. Ordinary workspace writes use atomic rename without a per-write `fsync`.
_Avoid_: fsync barrier

**Command Execution**:
A single foreground shell command whose result includes its outcome and a bounded view of its output.
_Avoid_: Persistent shell, background job

**Orphaned Pipe**:
An output pipe that stays open beyond the drain window after a **Command Execution** ends. Pike closes its reader and reports that output may be incomplete.
_Avoid_: Zombie process, command timeout

**Output Spill**:
Output saved separately so it can be read beyond the portion shown inline. Bash, Codemode, `grep`, **Lifecycle Hook** batch text and overflowed nested script results use spill files in a private `0700` per-**Session** directory (`<state>/artifacts/<session-id>/`, or a private `mkdtemp` fallback when no artifacts directory is configured) as `0600` regular files with Pike-generated names created exclusively, never derived from a **Tool Call** ID, and never overwrite earlier released files. Released spill files stay readable by their own **Session**. MCP temporary artifacts use their own naming.
_Avoid_: Full transcript, discarded output

**Script Execution**:
One isolated run of a Codemode script that uses **Tool Calls** for access to the workspace and external services.
_Avoid_: Persistent script session, plugin

**Script Store**:
Branch-scoped state shared across **Script Executions**. Only a completed script commits its changes to this state, independently of any effects of its **Tool Calls**.
_Avoid_: Global cache, worker memory

### Projection and Hosting

**Session Command**:
A request to the **Session Coordinator** to change session state or control work.
_Avoid_: Direct state mutation, shell command

**Read Model**:
The frontend-independent view of a **Session**’s state and work in progress. The history portion of a snapshot can cover the full history, the **Active Window** or metadata alone.
_Avoid_: Event stream, transcript

**Session Activity**:
The work or wait a frontend presents as the current state of a **Session**, derived from the **Read Model**. An open **Interaction Request** takes priority over the work awaiting its answer.
_Avoid_: Spinner state, busy flag

**Session Channel**:
The in-process interface through which frontends and the **Host Protocol** endpoint manage a live **Session**, submit **Session Commands** and observe the **Read Model**.
_Avoid_: Host Protocol, direct coordinator access

**Session Spec**:
The choices supplied when opening a **Session** or reusing a **Resident Session**. Some choices are fixed at creation, while others can change on reuse.
_Avoid_: Session Settings, saved history

**External Host**:
An application outside Pike that drives a **Session** over the **Host Protocol** and can present state and mediate **Interaction Requests**.
_Avoid_: Provider, Gateway, bare Host

**Host Protocol**:
The bidirectional protocol an **External Host** uses to exchange **Session Commands**, **Read Model** projections and **Interaction Requests** with Pike.
_Avoid_: Provider API, Session Channel

**Resident Daemon**:
A long-lived local process that keeps **Session Channels** available across headless invocations.
_Avoid_: Sidecar, daemon proxy

**Resident Session**:
A **Session** hosted by a **Resident Daemon** with at most one attached client. A keyed session can outlive its attachment, while an ephemeral one belongs to a single invocation.
_Avoid_: Cached session, warm worker

**Daemon Routing**:
The choice between running a headless invocation locally and sending it to an already running **Resident Daemon**.
_Avoid_: Daemon autostart, transparent proxy
