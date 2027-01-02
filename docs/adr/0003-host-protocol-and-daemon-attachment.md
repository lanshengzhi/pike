# ADR-0003: Native Host Protocol and Session Attachment

- Status: accepted

An External Host owns process supervision and orchestration across agents. A standalone stdio process serves one Session Channel. Keeping delegation outside the session lets the host decide how to schedule, interrupt and account for child work. A Resident Daemon can keep several independent channels warm when repeated process and connection startup would be costly. A supervising host can bind the daemon’s lifetime to its own so an unexpected host exit does not leave it running.

The versioned [Host Protocol](../host-protocol.md) exposes the same Session Commands and Read Model that built-in frontends use through the Session Channel. A native contract lets a host observe admission, tool progress, pending questions and completion without reconstructing session state from streamed text or embedding control instructions in prompts. Both transports share a Session Spec. Keyed reuse rejects changes to creation settings so an existing session cannot silently acquire a different workspace or startup configuration.

Both transports require a newline before dispatch. An unfinished frame at EOF can contain valid JSON, so parsing the remainder could execute a command the host never finished sending. Pike rejects unknown fields throughout each request and reply so a misspelled field cannot silently change the meaning of a Context Handoff or an Interaction Request. See [L6 Q108](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254041895) and [L6 Q133](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254222313).

## Projection and interaction

The initial snapshot can include full history, the Active Window or just history metadata. Each subsequent patch advances the revision by one so the host can detect gaps. A host that already displays the history can avoid transferring it again and request full history on demand with `get_history`.

The Turn ID ties progress and completion to a Prompt Run. An Interaction Request needs its own identity because questions can arise during a run or while the session is Idle. Even over stdio, Pike can ask a question while a command is pending. The host must match each reply and withdrawal to the individual request. A credential renewal also depends on the server connection that prompted it, which can change while the host is answering.

A daemon attachment dedicates one Unix socket connection to one channel under [ADR-0001](0001-opt-in-daemon-routing.md). This costs a descriptor per attachment but keeps a slow reader from blocking another session’s questions. Closing the host connection interrupts the active Prompt Run, clears queued input and cancels pending interactions.
