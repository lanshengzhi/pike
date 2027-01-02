# Pike

Linux-native C++23 coding-agent runtime (`-fno-exceptions -fno-rtti`).

## Before changing code

- Check [architecture rules](scripts/check_architecture_rules.py) for permitted dependencies, header visibility and budgets. Keep [CMake checks](cmake/ArchitectureBoundary.cmake) in sync. File and environment budgets only shrink. Split a responsibility or pass resolved inputs down when a change would exceed a budget.
- For design, terminology or ADR work, read [domain guidance](docs/agents/domain.md). For behavioral comparisons, follow [ADR-0014](docs/adr/0014-behavioral-references-and-independent-architecture.md).
- For GitHub issues, read [issue tracker conventions](docs/agents/issue-tracker.md). For triage or workflow labels, also read [triage labels](docs/agents/triage-labels.md).
- For PR or diff review, use [coding standards](CODING_STANDARDS.md) for judgement calls and [review checklist](docs/agents/review-checklist.md) for verification, concurrency, and brief templates. Check [short-lived lessons](docs/agents/lessons.md) for recent pitfalls not yet automated away.

## Verification

- Start a bug fix with a public regression. Watch it fail for the expected reason before editing production code. Include failing and passing output in PR Evidence, or explain why a test cannot reproduce it.
- For queues, stores and lifecycles, add a seeded, shrinking property test with an independent model and `CheckExhaustive` for short sequences. See [PropertyTest.hpp](tests/support/PropertyTest.hpp). Replay with `PIKE_PROPERTY_SEED` and vary `PIKE_PROPERTY_RUNS` or `PIKE_PROPERTY_DEPTH` for deeper searches.
- Expose necessary same-layer test seams in `include/pike/<layer>/internal/`. Each test file must compile standalone and in unity batches under Clang and GCC.
- Run targeted tests with `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]` or add `--sanitize` for ASan/UBSan. Use `./scripts/check_journeys.sh --list` to find offline acceptance cases. The [stop hook](scripts/agent_stop_hook.py) runs journeys after code changes since `main` unless `PIKE_STOP_HOOK=0`.
- Default `pike` builds disable process dumping at startup (L5 Q322), so same-user `gdb`/`strace` attach and `/proc/<pid>/environ` or `mem` reads are refused. For debugging with core dumps or an attached tracer, configure a separate build tree with `-DPIKE_PROCESS_DUMPABLE=ON` (CMake option only, never an environment variable). See [process memory and environment](docs/usage.md#process-memory-and-environment).
- A failed `REQUIRE` (or `FAIL`) reports file, line and values and ends its test process at once (no C++ exceptions; enforced by [RunnerListener](tests/support/TestRunnerSupport.hpp)). Destructors in that test do not run, so `check.sh` runs each attempt under a `PR_SET_CHILD_SUBREAPER` wrapper to kill its entire descendant tree (including `setsid()` grandchildren), force-removes its temporary directory (including read-only subdirectories) and any `TempDir` created outside `PIKE_TEST_TMPDIR` (via `PIKE_TEST_CLEANUP_DIRS_FILE`), reruns the remaining cases in a new process (honoring `--abort-after`, `--first`/`--last`, and `--order-by`), and on failure names every selected case as `passed`, `failed` or `not run`. Clean suites stay quiet on stderr and print only the `PASS:` summary. Use `CHECK` when the test should continue after failure. Put temporary files under `TMPDIR` (default in `TempDir`) or another `TempDir` and clean child processes through RAII so normal runs also leave nothing behind. `PIKE_TEST_JOBS` sets parallel shard count (default up to 4); sharding is skipped for doctest query and sharding-incompatible flags.
- For Worker sandbox changes, run `python3 scripts/audit_worker_syscalls.py --pike build/release/pike`.
- **Before completion, run `./scripts/check.sh`.** It includes changed-file lint since the merge base with `main` (including [check_gcc_release.py](scripts/check_gcc_release.py), which checks changed C++ files under `g++ -O3 -D_FORTIFY_SOURCE=3 -c -o /dev/null` unless `PIKE_SKIP_GCC_CHECK=1`). Install pinned tools with `./scripts/install-lint-tools.sh` if needed. Targeted runs and journeys do not replace this gate.
- Keep [protected expectations](scripts/check_acceptance_changes.py) independent of the implementation. Only change existing expectations when the required behavior changes. Explain the decision in the PR. Only the maintainer applies `acceptance-change-approved`.

## Delivering a change

Keep each commit buildable and focused on one independently reversible intent. Separate mechanical moves from behavior changes. Use a concise `<type>(<scope>): <what>` subject. State the effect and why it matters, using the body when the subject alone is insufficient. The person merging checks that the final squash message preserves both.

Update affected help, examples, guides, ADRs, terms and checks with the behavior they describe. Remove obsolete paths, permissions, exceptions and references in the same change. Keep plans and remaining work on the issue tracker. Link to an existing definition or derive a view when another audience needs the same fact.
