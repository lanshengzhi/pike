# ADR-0011: Synchronous Command Execution Contract and Background Job Removal

- Status: accepted

Pike adopts a minimal, synchronous `bash` tool contract (`{ command, timeout? }`, synchronous foreground execution, no default timeout) and removes `bash_stop` together with the entire session-scoped **Background Job** subsystem (`background: true`, dual-clock auto-detach, `bg_N` handles, synthetic completion wakeups, TUI `/jobs`, and **Host Protocol** background-job commands/patches). A single synchronous shell contract avoids burning a default **Tool Schema** on job control, keeps model-facing tool behavior uniform across interactive and headless modes, and removes synthetic wake-turn orchestration complexity for **External Hosts**.

## Considered Options

- **Keep `bash_stop` alongside auto-backgrounding and `background: true`**: We did this, and dropped it, because interactive and `--mode host` sessions exposed a 10th default tool (`bash_stop`) for job control, auto-detached long-running commands into `bg_N` jobs that forced **Session Coordinator** to inject synthetic wakeup turns, and required **External Hosts** to implement background-wait/stop orchestration (`t3_background_wait`, `stopTask`, `deliver_background_completions`).
- **Remove only `bash_stop` while keeping `background: true` and auto-detach**: Rejected because the model would still see `background` in the `bash` schema and receive `bg_N` detachments with no way to stop a runaway job it started.
- **Keep **Background Jobs** as a host/TUI-only subsystem after removing the model surface**: Rejected because once `bash` cannot detach, no caller can create a **Background Job**, leaving dead executor phases, **Read Model** state, and **Host Protocol** frames.
- **Keep the 120s default foreground timeout (or 1800s yield clamp)**: Rejected in favor of strictly on-demand timeouts: commands run without a default timeout unless the model passes an explicit positive `timeout` (in seconds), at which point the process group is terminated (`SIGTERM` → grace → `SIGKILL`). Intentional shell backgrounding remains possible through ordinary shell syntax (e.g., `nohup cmd >log 2>&1 &`), which returns immediately without Pike tracking a job handle.

## Consequences

- **Tool surface & `BashExecutor`**: `bash_stop`, `ToolKind::kBashStop`, `BashStopArgs`, `BashArgs::background`, `Detached`, and `ToolPipeline`'s background-job observers/stop methods are deleted. `BashConfig::default_timeout` defaults to `0` (no default timeout), explicit `timeout` values are no longer clamped at 1800s, and `BashDetailsWire` carries `timeout_ms` instead of `foreground_timeout_ms` / `requested_timeout_ms` / `job_id`.
- **Session & Host Protocol**: `StopBackgroundJob`, `switch_branch.stop_background_jobs`, `BackgroundJobStarted`/`BackgroundJobFinished` patches, `ReadModel.active_background_jobs`, `quiescent()`, synthetic `QueuedPrompt`/`PromptAdmitted` wakeups, and the `stop_background_job` **Host Protocol** command are removed. Daemon idle-TTL eviction and `daemon_list_sessions` use `turn_settled()`.
- **TUI**: `/jobs`, the footer's `bg: N running` indicator, `bash_stop` tool cards, and `[background]` transcript cards are removed; interrupting a run cancels its foreground `bash` process group directly.
- **Codemode projection & child-work ownership**: The former Background Job host-projection decision is retired along with `t3_background_wait` / `supportsBackgroundWait`; **Script Execution** (`codemode`) single-`dynamic_tool` projection and exclusive `t3-code` MCP child-work delegation boundaries are consolidated in `ADR-0002`.
