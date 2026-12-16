---
name: pike-vs-pi-benchmark
description: Run the Pike-vs-Pi performance and daily-development comparison on a target repository.
disable-model-invocation: true
---

# Pike vs Pi benchmark

Run when asked to compare this Pike against the locally installed Pi on a target repository — performance, memory, CPU, turns, TUI rendering, cache, or "does Pike beat Pi" questions.

The repo-tracked harnesses under `scripts/bench/` are the executable source of truth. This skill supplies the run order, the scenario catalogue, and the interpretation rules. See [REFERENCE.md](REFERENCE.md) for scenario definitions, pitfalls, and the v12 sanity numbers before interpreting any result.

## 1. Pin both binaries

Record, into the result header:

- `git -C <pike-repo> rev-parse --short HEAD`
- `build/release/pike --version`
- `pi --version` (when comparing against a local Pi source checkout such as `/home/lansy/Work/github/coding-agent/pi`, also record `git -C <pi-repo> rev-parse --short HEAD`, rebuild `npm --prefix <pi-repo>/packages/coding-agent run build`, and pass `--pi-repo <pi-repo> --pi-flavor node|bun` so Node-bundle vs Bun-binary overhead is never mixed silently)
- exact provider, model id, thinking level, aligned wire protocol (use `--protocol openai_responses` / `PIKE_BENCH_PROTOCOL=openai_responses` on OpenAI/Codex models so isolated Pike and Pi configs both exercise Freeform Lark grammar), and active tool set (Pike defaults to 6 tools `read,bash,edit,write,grep,find`; Pi defaults to 4 tools `read,bash,edit,write`, so coding PK runs separate `pi_default` from `pi_aligned` (`--tools +grep,+find`); `codemode` is off by default and opted in via `--tools +codemode` / `--include-codemode`)

Completion: the header contains every pinned value and both `--version` commands returned 0.

## 2. Verify the candidate

Run `./scripts/check.sh` from the Pike checkout. Rebuild with `cmake --preset release && cmake --build build/release -j4`.

Completion: the gate printed `PASS` with case/assertion counts, and `build/release/pike` is newer than the pinned HEAD.

## 3. Run the repo-tracked suites

```sh
python3 scripts/bench/run_bench.py --suite offline
python3 scripts/bench/run_bench.py --suite tui    --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite jsonl  --compare scripts/bench/baselines/v12.json -- \
  --sample real_20mb=/path/to/20mb.jsonl \
  --sample real_46mb=/path/to/46mb.jsonl \
  --sample real_139mb=/path/to/139mb.jsonl
python3 scripts/bench/run_bench.py --suite daemon --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite search --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite codemode --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite long --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite host_features --compare scripts/bench/baselines/v13.json
python3 scripts/bench/run_bench.py --suite core
python3 scripts/bench/run_bench.py --suite coding --pi-repo /home/lansy/Work/github/coding-agent/pi -- --trials 3
# Optional coding tier shortcuts: --tier core (K1-K4), --tier hard (K5-K8), --tier deep (K9-K11, 155-240 KiB non-saturated repos), --tier all (K1-K11)
python3 scripts/bench/run_bench.py --suite coding --pi-repo /home/lansy/Work/github/coding-agent/pi -- --tier deep --trials 3
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/target-repo -- --only c2 --trials 3
# Or run only the live multi-tool codemode & Script Store parity scenarios (C1-C4):
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/target-repo -- --only codemode --trials 3
# Optional containerized Terminal-Bench / Harbor cross-harness PK (symmetric Pike vs Pi adapters):
# harbor run --dataset terminal-bench@2.0 --agent-import-path scripts.bench.harbor_pike_agent:PikeHarborAgent --model kimi-coding/kimi-for-coding
# PI_HARBOR_TOOLS=+grep,+find harbor run --dataset terminal-bench@2.0 --agent-import-path scripts.bench.harbor_pi_agent:PiHarborAgent --model kimi-coding/kimi-for-coding
```

Set `PIKE_BENCH_PROVIDER`, `PIKE_BENCH_MODEL`, `PIKE_BENCH_THINKING` (and optionally `PIKE_BENCH_PROTOCOL`) to the same values pinned in step 1. Supply JSONL samples through `PIKE_BENCH_JSONL_MANIFEST` or `--sample` — keep private paths out of committed manifests. Read `scripts/bench/README.md` for each harness's own flags.

Completion: every selected suite wrote `build/bench/<suite>/summary.json`, the runner exited 0, and no profile reported `all_ok: false`. On exit 1/2/3, fix the harness or environment before continuing; compare only complete runs.

## 4. Run the target-repo scenarios

Pick the scenarios from [REFERENCE.md](REFERENCE.md) that match the request. Drive each arm — Pike cold (`--no-daemon`), Pike `--daemon=on` warm (when daemon routing is in scope), Pike codemode (`--tools +codemode --codemode-mode on` unguided/guided and `--codemode-mode only`), Pi clean default, and Pi codemode (`-e builtin:codemode --tools +codemode` with isolated `settings.json` `codemode.mode` `on`/`only`) — through Pike's `--mode host` (Host Protocol v1) / Pi's `--mode rpc` (for S3/`C4` multi-turn sessions) or `-p --mode json` (for single-shot S1/search-edit/`C1`–`C3` runs; Pike emits `snapshot`/`patch` frames parsed by `scripts/bench/pike_protocol.py`) with byte-identical prompts in disposable worktrees of the target repo. For every scenario capture:

- LLM turns, tool mix (`read`/`edit`/`bash`/`grep`/`find`, plus `codemode` call count, natural trigger rate in unguided `mode=on`, deterministic routing in `mode=only`, and Script Store persistence/zero-rescan reuse in `C4`), and tool errors
- Self CPU, peak/steady PSS (for `--daemon`, report client and resident daemon PSS/CPU separately and verify `requests_handled` increments via `pike daemon status --json`), wall time, and TTFT
- first-turn input/cache-read tokens, steady-turn cache-hit %, and in-session cache collapse count for cache scenarios
- correctness gate (hidden tests, compile result, or exact answer count) — and when running multiple live trials (`k >= 3`), report both capability (`pass@k`) and reliability (`pass^k`) rather than a single lucky run

Completion: every selected arm has a complete record for every selected scenario, daemon routing was verified without bypass where used, and every correctness gate passed.

## 5. Compare against the baseline

`--compare` treats every numeric leaf as lower-is-better, allows 10% drift by default, exits 1 on regression, 2 when no shared metrics exist, and 3 when a run failed. Check the printed `compared` count: suites without baseline coverage are listed in the `NOTE` line.

Completion: the regression list is empty (or every regression is explained in the report with a root cause), and the compared metric count is nonzero.

## 6. Report

Build an HTML comparison with `html_preview` then `html_render`: for Coding PK (`--suite coding`), present the four-quadrant scorecard (**Quality**: `pass@k`/`pass^k`/paired win-tie-loss, **Efficiency**: turns/wall/edit-error rate, **Economics**: USD per solved task/cache hit %, **Runtime**: Self CPU/PSS/TTFT) alongside Pike vs `pi_default` (4 tools) and `pi_aligned` (6 tools); for runtime suites, one panel per axis with Pike (cold / `--daemon`) and Pi side by side with ratios, plus a short "remaining gaps" section. Include measured numbers, not adjectives. Name the raw `summary.json` paths and the pinned versions. State limitations (host load, scripted vs live evidence, model/protocol alignment, blocked pairs if any, provider-side cache behaviour) next to the number they qualify.

Completion: the visual was rendered above the reply, and the reply names the raw result paths and the repo state (branch, commits, pushed or not).

## 7. Clean up

Stop any test resident daemon (`pike daemon stop --daemon-socket <sock>`), remove every `/tmp/pike-bench-*` / `/tmp/pike-pi-*` directory and disposable worktree, verify the target repo and Pike checkout are clean, and leave `~/.config/pike` / `~/.local/share/pike` / `~/.pi` untouched.

Completion: no test daemon or temporary dirs remain, both repos report a clean tree, and no push or PR was made unless the user asked for one.
