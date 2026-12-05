---
name: pike-vs-pi-benchmark
description: Run the Pike-vs-Pi performance and daily-development comparison on a target repository.
disable-model-invocation: true
---

# Pike vs Pi benchmark

Run when asked to compare this Pike against the locally installed Pi on a target repository — performance, memory, CPU, turns, TUI rendering, cache, or "does Pike beat Pi" questions.

The repo-tracked harnesses under `scripts/bench/` are the executable source of truth. This skill supplies the run order, the scenario catalogue, and the interpretation rules. See [REFERENCE.md](REFERENCE.md) for scenario definitions, pitfalls, and the v10 sanity numbers before interpreting any result.

## 1. Pin both binaries

Record, into the result header:

- `git -C <pike-repo> rev-parse --short HEAD`
- `build/release/pike --version`
- `pi --version`
- exact model id and thinking level used for both arms

Completion: the header contains all four values and both `--version` commands returned 0.

## 2. Verify the candidate

Run `./scripts/check.sh` from the Pike checkout. Rebuild with `cmake --preset release && cmake --build build/release -j4`.

Completion: the gate printed `PASS` with case/assertion counts, and `build/release/pike` is newer than the pinned HEAD.

## 3. Run the repo-tracked suites

```sh
python3 scripts/bench/run_bench.py --suite offline
python3 scripts/bench/run_bench.py --suite tui   --compare scripts/bench/baselines/v10.json
python3 scripts/bench/run_bench.py --suite jsonl --compare scripts/bench/baselines/v10.json -- \
  --sample real_20mb=/path/to/20mb.jsonl \
  --sample real_46mb=/path/to/46mb.jsonl \
  --sample real_139mb=/path/to/139mb.jsonl
python3 scripts/bench/run_bench.py --suite core
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/target-repo
```

Set `PIKE_BENCH_PROVIDER`, `PIKE_BENCH_MODEL`, `PIKE_BENCH_THINKING` to the same values pinned in step 1. Supply JSONL samples through `PIKE_BENCH_JSONL_MANIFEST` or `--sample` — never commit manifests containing home paths. Read `scripts/bench/README.md` for each harness's own flags.

Completion: every selected suite wrote `build/bench/<suite>/summary.json`, the runner exited 0, and no profile reported `all_ok: false`. On exit 1/2/3, fix the harness or environment before continuing; never compare incomplete results.

## 4. Run the target-repo scenarios

Pick the scenarios from [REFERENCE.md](REFERENCE.md) that match the request. Drive each arm through `pike --mode rpc` and `pi --mode rpc` with byte-identical prompts, in a disposable worktree of the target repo. For every scenario capture:

- LLM turns, tool mix (`read`/`edit`/`bash`/`codemode`), and tool errors
- Self CPU, peak/steady PSS, wall time
- first-turn input/cache-read tokens for cache scenarios
- correctness gate (hidden tests, compile result, or exact answer count)

Completion: both arms have a complete record for every selected scenario, and every correctness gate passed.

## 5. Compare against the baseline

`--compare` treats every numeric leaf as lower-is-better, allows 10% drift by default, exits 1 on regression, 2 when no shared metrics exist, and 3 when a run failed. Check the printed `compared` count: suites without baseline coverage are listed in the `NOTE` line.

Completion: the regression list is empty (or every regression is explained in the report with a root cause), and the compared metric count is nonzero.

## 6. Report

Build an HTML comparison with `html_preview` then `html_render`: one panel per axis, Pike and Pi side by side with the ratio, plus a short "remaining gaps" section. Include measured numbers, not adjectives. Name the raw `summary.json` paths and the pinned versions. State limitations (host load, scripted vs live evidence, provider-side cache behaviour) next to the number they qualify.

Completion: the visual was rendered above the reply, and the reply names the raw result paths and the repo state (branch, commits, pushed or not).

## 7. Clean up

Remove every `/tmp/pike-bench-*` / `/tmp/pike-pi-*` directory, verify the target repo and Pike checkout are clean, and leave `~/.pike` / `~/.pi` untouched.

Completion: no temporary dirs remain, both repos report a clean tree, and no push or PR was made unless the user asked for one.
