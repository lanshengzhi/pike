# Pike

Linux-native C++23 coding-agent runtime (`-fno-exceptions -fno-rtti`).

## Layout

- Layers, lowest first: `support` → `config` → `ai` → `tools` → `session` → `frontend`, then `agents` → `cli` beside `tui`, then `app`. A layer includes only lower layers; `scripts/check_architecture_rules.py` holds the exact DAG and every mechanical rule.
- Header tiers: `include/pike/<layer>/` is the cross-layer contract, `include/pike/<layer>/internal/` is visible to that layer and tests only, `src/<layer>/` is private.
- Homes a layer name hides: Host Protocol and the daemon live in `cli`; `frontend` is the `SessionChannel` composition root that `cli` and `tui` both open sessions through; MCP, codemode, Lifecycle Hooks, and Execution Policy live in `tools`.
- Ratchets: `FILE_LINE_BUDGETS` and `ENV_READ_BUDGETS` in the rules script only go down. Over budget means split the file or pass the value down from `config`/the frontend.

## Verification

- Targeted tests: `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]`
- Sanitizers (ASan/UBSan): `./scripts/check.sh --sanitize "<test-pattern>"`
- Core journeys: `./scripts/check_journeys.sh` (`--list` for the checklist) is a quick offline acceptance pass over critical user flows; it does not replace the finish gate.
- Stop hook: `scripts/agent_stop_hook.py` runs the journeys when a Claude Code, Codex, or Pike turn ends with code changes since `main`; `PIKE_STOP_HOOK=0` opts out.
- Finish gate (required before completion): `./scripts/check.sh`. It lints everything changed since the merge-base with `main` and fails when a lint tool is missing; install the pinned ones once per machine with `./scripts/install-lint-tools.sh`.
- Bug fixes start with a failing test: reproduce the bug through public behaviour, watch the test fail for the expected reason before touching production code, then fix. Put the failing and passing output in the PR's Evidence section; if a test cannot reproduce it, say why there.
- Acceptance expectations (E2E cases, Host Protocol goldens, verification scripts, CI; list in `scripts/check_acceptance_changes.py`): never change existing ones to make an implementation pass. Change them only when the required behaviour changed, and say so in the PR. Only the maintainer applies the `acceptance-change-approved` label.
- State machines (queues, stores, lifecycles): add a seeded, shrinking property test with an independent model (`tests/support/PropertyTest.hpp`, plus `CheckExhaustive` for short sequences); replay a failure with `PIKE_PROPERTY_SEED=<n>`, search harder with `PIKE_PROPERTY_RUNS=<n>` or `PIKE_PROPERTY_DEPTH=<n>`.
- Testing module internals: tests can't include `src/` headers (enforced by the architecture rules); lift the seam to `include/pike/<module>/internal/` like `RenderScheduler.hpp`.
- Test files compile standalone: each includes what it uses instead of borrowing from unity-batch neighbours (`python3 scripts/check_test_tus.py` checks all of them), and unity batches compile under Clang as well as GCC (`python3 scripts/check_unity_batches.py`).
- Worker sandbox audit: `python3 scripts/audit_worker_syscalls.py --pike build/release/pike` diffs the codemode worker's real syscalls (traced with `PIKE_CODEMODE_SECCOMP=off`) against its seccomp allowlist.

## Agent skills

- **Issue tracker**: When reading, filing, or linking GitHub issues or tickets in `lanshengzhi/pike`, read [docs/agents/issue-tracker.md](./docs/agents/issue-tracker.md).
- **Triage labels**: When triaging issues or applying canonical workflow labels, read [docs/agents/triage-labels.md](./docs/agents/triage-labels.md).
- **Domain docs**: When designing, naming domain concepts, or checking ADRs (single-context layout), read [docs/agents/domain.md](./docs/agents/domain.md).
