# ADR-0001: Opt-In Daemon Routing Without Implicit Auto-Spawn

- Status: accepted

Headless invocations (`-p`, `--mode json`, `--mode host`, originally `--mode rpc` prior to `ADR-0003`) default to **Daemon Routing** `off`, never implicitly spawn a **Resident Daemon** in `auto` mode, and enforce single-client exclusive attachment on every **Resident Session**. We chose explicit daemon startup and 1:1 session ownership so CLI runs, scripts, and tests never leak orphan background processes or contend over a single-writer **Session Channel**.

## Considered Options

- **Implicit auto-spawn on `auto` (like Gradle/Watchman)**: Removes the explicit `pike daemon start` step, but creates hidden background processes that outlive scripts, complicate CI/worktree cleanup, and blur profile (`--agent-dir`) ownership.
- **Multi-client shared attachment on keyed sessions**: Lets multiple processes observe or submit to one keyed **Resident Session** concurrently, but complicates **Prompt Run** ownership, disconnect abort semantics, and backpressure across unequal readers.

## Consequences

- Operators opt into warm routing via `--daemon[=auto|on|off]` or `PIKE_DAEMON`; explicit `--daemon-key` requires a live daemon rather than silently dropping the key and falling back locally.
- Setting `PIKE_DAEMON` in a shell environment is ignored by non-routed modes (interactive TUI, `--mode agents`, subcommands), while explicit `--daemon=on` or `--daemon-key` with those modes fails fast as a CLI error.
- Eviction applies only to keyed **Resident Sessions** that are **Settled** (no active **Prompt Run** or queued messages) and detached from any client.
