# ADR-0001: Opt-In Daemon Routing

- Status: accepted

Daemon Routing defaults to running headless invocations in process. An operator or an External Host explicitly starts a Resident Daemon and owns its lifetime and configuration profile. That costs a separate startup step, but lets a script or test finish without leaving a background process tied to its workspace.

Automatic routing may reuse an existing daemon with a matching profile. It can fall back locally if connection or profile verification fails, before submitting work. Once work has been sent, retrying locally could duplicate its effects. A routed invocation with a session key requires a live daemon because local fallback would silently lose session continuity.

Each Resident Session admits one attached client at a time. This gives one client responsibility for input, pending questions and interruption on disconnect. Ephemeral sessions end with the invocation or disconnect. Keyed sessions can survive detachment, but only a detached, Settled session is eligible for eviction. A session can be Idle with input still queued.
