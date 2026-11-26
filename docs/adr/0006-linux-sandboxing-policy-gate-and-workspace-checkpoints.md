# Linux Sandboxing, Suspendable PolicyGate, and Non-Invasive Workspace Checkpoints

Status: accepted

## Context

Tool execution runs arbitrary workspace commands and file edits on behalf of a model while sharing a single-threaded reactor ([ADR-0001](./0001-single-threaded-epoll-coroutines-and-offload-pool.md)) and headless/remote frontends ([ADR-0002](./0002-three-stage-message-model-and-single-read-model.md)). Best-effort sandboxing that silently degrades, UI-bound approval prompts, or undo mechanisms that mutate the user's Git index create silent security gaps and corrupt operator state.

## Decision

1. **Fail-closed pre-exec Linux sandboxing:** `ProcDriver` applies pre-exec Linux isolation (`PR_SET_NO_NEW_PRIVS`, resource limits, `Landlock` filesystem rules, canonical symlink-aware path confinement protecting repository/worktree/credential paths, and network isolation via an unprivileged `CLONE_NEWUSER | CLONE_NEWNET` namespace with a Landlock ABI v4 TCP fallback). When disabled networking has neither kernel mechanism or `readable_paths` confinement lacks Landlock support, execution fails closed with `EOPNOTSUPP` rather than running unconfined.
2. **Suspendable `PolicyGate` authorization:** Pre-execution authorization lives inside `pike_session` as a transport-agnostic `PolicyGate` classifying tool calls as allowed, requiring operator approval, or denied. Pending approvals suspend the active `Prompt Run` coroutine until a decision arrives over `SessionChannel` or ACP, and fail closed in non-interactive runs.
3. **Non-invasive `Workspace Checkpoint` snapshots:** Mutating tool boundaries capture workspace trees via `WorkspaceSnapshotter` using a race-free per-operation Git shadow index pinned under private snapshot refs, allowing turn or branch restore without touching the operator's staging index or commit history.

## Considered Options

- **Warn-and-continue sandbox degradation on older/restricted kernels.** Rejected: turns explicit isolation guarantees into silent bypasses.
- **Frontend-owned confirmation modals or command-regex blockers.** Rejected: cannot be enforced uniformly across TUI, CLI, ACP, and subagent runs, and breaks `Headless Core` isolation.
- **Git stash or auto-commit undo.** Rejected: pollutes the operator's Git index, stash stack, and commit graph.

## Consequences

Security and rollback invariants hold identically across interactive TUI, headless CLI, ACP, daemon, and subagent execution without blocking the `EventLoop`.
