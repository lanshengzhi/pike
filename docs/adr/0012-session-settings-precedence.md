# ADR-0012: Session Settings Precedence

- Status: accepted

**Session Settings** resolve in one fixed order: what the user chose for this session, then what the active branch recorded, then `config.json` (project over user), then the built-in default. The **Read Model** shows the resolved value and inference uses the same one. The rules follow Pi except where listed below.

## Considered Options

- **Write every toggle to the user's `config.json`, as Pi does**: Rejected for host commands. A **Resident Daemon** serves several sessions, and one host turning retries off must not change the others or the user's file. The TUI settings menu still saves, because there the user is editing their configuration.
- **Let the global `default_thinking` replace the current level on every model switch, as Pi does**: Rejected because it discards a level the user picked for this session. The order is the level named in the scoped model list, the model's own `tui.model_thinking_levels` entry, the user's choice, then the default.
- **Let a project override silently defeat a setting the user just saved, as Pi does**: Rejected. The current session honours the change, and the TUI says that the project's config still applies to new sessions.
- **Store only the clamped thinking level**: Rejected because resuming would forget that the user asked for more than the last model could do.

## Consequences

- **Owner**: `SessionSettings` (`include/pike/session/SessionSettings.hpp`) holds every source and applies these rules. It does no I/O: the **Session Coordinator** feeds it changes and publishes what moved, and a **Prompt Run** only reads the resolved values.
- **Thinking**: `off` is a choice like any other level; only a branch that recorded no level uses the default. `thinking_level_change` records keep the level in effect in `thinking_level` and add an optional `requested_level` when it differs from the choice. A change record outranks assistant turns, which can commit after the user already picked another level.
- **Launch values**: a model or thinking level named on the command line or in `SessionSpec` outranks the history of the session being resumed, including one picked from the `pike --resume` list. Later resumes in the same process follow history.
- **Branches**: `switch_branch` restores the branch's model and thinking level (`ADR-0007`). Pi keeps the current ones.
- **Session commands**: `set_auto_retry`, `set_auto_compaction`, `set_queue_mode`, and `set_cache_policy` end with the session. They survive `/reload`, but a new, resumed, forked, cloned, or imported session starts from `config.json`.
- **Disk**: hand edits to `config.json` apply on `/reload`. Saving one item in the settings menu applies that item only.
- **Active Prompt Run**: retry, compaction, thinking, and cache settings are read at each decision, so a change applies to the next one, including the retries of a compaction or branch summary. Spent attempts still count, and a backoff already under way keeps its delay. `switch_model` stays idle-only (`ADR-0008`).
- **Retry**: the switch and the attempt budget are separate. `PIKE_RECOVERY_MAX_RETRIES` sets only the budget.
- **Publishing**: `session_settings_changed` reports every change in one patch, before the history records that repeat it, so no subscriber sees a new model beside the old thinking level. `branch_switched` and `session_replaced` carry the model and level they move to. `resources_reloaded` describes files and changes none.
