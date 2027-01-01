# Agent Review Checklist & Brief Template

Concrete checklist for implementing, reviewing, and dispatching work in Pike.
Complements [CODING_STANDARDS.md](../../CODING_STANDARDS.md) and
[AGENTS.md](../../AGENTS.md).

## Review checklist (two axes)

### Spec & correctness

- **Reproduces before fix**: new regression test fails on the old code with a
  behavioral failure (not a compile error, skip, or unrelated harness crash).
- **Break it on purpose**: verify a guard/test goes red when the guarantee it
  names is reverted or weakened (e.g., confirm a frontend check catches a real
  warning rather than silently passing).
- **Reaches every sibling**: grep for the same pattern across callers, option
  forms, and helper files before closing (e.g., fixing `(void)::write()` in one
  test file means grepping other modified test helpers too).
- **No hidden bypasses**: default CI/suite runs must exercise the regression;
  do not hide required checks behind manual environment flags or leave known
  option paths silently unrecovered.
- **Scope & protected files**: changes touch only what the goal needs. List
  every modified protected file from `scripts/check_acceptance_changes.py` and
  explain the required behavior change; leave `acceptance-change-approved` for
  the maintainer.

### Standards & verification

- **Follows [CODING_STANDARDS.md](../../CODING_STANDARDS.md)** and
  [architecture rules](../../scripts/check_architecture_rules.py) (budgets only
  shrink).
- **Cross-compiler & release flags**: changed C++ files pass
  [check_gcc_release.py](../../scripts/check_gcc_release.py)
  (`g++ -O3 -D_FORTIFY_SOURCE=3 -c -o /dev/null`) as well as Clang Debug.
- **Record from the finished head**: commit bodies record the exact commands
  and final results run at the pushed `HEAD` (never "still running at push" and
  never truncated through `| tail` when diagnosing a failure).
- **Red on `main` is tracked**: never wave away a failing test as "pre-existing
  on `main`" without linking an existing issue or filing a new one with
  `file:line` and captured output (e.g.
  [#353](https://github.com/lanshengzhi/pike/issues/353)).

## Local concurrency discipline

- **One full `./scripts/check.sh` per machine at a time.** Parallel full builds
  evict shared `ccache` entries, collapse `CMAKE_BUILD_PARALLEL_LEVEL`, and
  trigger load-sensitive timing flakes.
- Keep parallel race/agent runs to at most 2 concurrent worktrees and stagger
  their final full `./scripts/check.sh` runs. Use targeted
  `./scripts/check.sh "<pattern>"` while iterating.

## Task / race brief template

Include every item directly in the brief (do not rely solely on "read skill X"):

1. **Workspace isolation**: stay strictly inside the assigned worktree and
   branch; never `checkout`/`switch`/`commit` in the primary checkout or inspect
   competing race branches.
2. **Red-green requirement**: write the public regression first, capture its
   failing output before editing production code, then make it pass.
3. **Always-on protection**: regression tests for required behavior must run in
   the default suite, not behind a manual opt-in env flag.
4. **Two-axis review before handoff**: explicitly run both Spec and Standards
   review against the diff and fix real findings before reporting done.
5. **Single full gate**: iterate with targeted `./scripts/check.sh "<pattern>"`
   and run one full `./scripts/check.sh` at the end (no PR unless asked).
6. **Report fields**: branch, commit SHA, files touched, protected files
   touched, red output, green gate output, review findings (or none), and any
   pre-existing flakes with `file:line` and log path.
