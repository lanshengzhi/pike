# Performance regression harnesses

Linux-only, on-demand benchmarks for Pike and (optionally) Pi. They use real PTYs, `/proc`, Pike's versioned Host Protocol (`--mode host`) alongside Pi's `--mode rpc`, and synthetic or explicitly supplied JSONL fixtures (auto-converting Pi v3 samples to Pike v4 snake_case in temporary staging). No benchmark runs as part of the normal test gate.

## Safety and defaults

- Pike defaults to `build/release/pike`; Pi comes from `PI_BIN` or `PATH`. Override either with `--pike-bin` / `--pi-bin` (or `PIKE_BIN` / `PI_BIN`), or point directly at a local Pi source checkout via `--pi-repo /path/to/pi [--pi-flavor auto|node|bun]` (or `PI_REPO` / `PI_FLAVOR`) to pin its git commit and Node-bundle vs Bun-binary flavor.
- Results default below `build/bench/`. Every run creates an isolated `/tmp/pike-bench-*` tree, redirects `HOME`, XDG state, and agent directories there, and removes it in `finally`. User `~/.pike` and `~/.pi` state is never used.
- The TUI resize/typing fixture is synthetic by default. `--history-jsonl PATH` can supply another history without embedding a machine-specific path.
- Real JSONL inputs are opt-in and read-only. The harness hashes originals before and after, verifies each staged/working copy with SHA-256, and removes all copies.

## Runner

From the repository root:

```sh
# Existing offline build/microbenchmark suite; this delegates to scripts/bench_offline.py.
python3 scripts/bench/run_bench.py --suite offline -- --no-build

# PTY: cold start, 200/400 tok/s ANSI+CPU, resize PSS swing, keystroke bytes.
python3 scripts/bench/run_bench.py --suite tui --compare scripts/bench/baselines/v12.json

# Real JSONL cold-load and peak PSS. IDs real_20mb/real_46mb/real_139mb match v12.json.
python3 scripts/bench/run_bench.py --suite jsonl --compare scripts/bench/baselines/v12.json -- \
  --sample real_20mb=/path/to/20mb.jsonl \
  --sample real_46mb=/path/to/46mb.jsonl \
  --sample real_139mb=/path/to/139mb.jsonl

# Offline cold vs --daemon warm-start latency and PSS (-p, --mode json, --mode host).
python3 scripts/bench/run_bench.py --suite daemon --compare scripts/bench/baselines/v12.json

# Offline native grep/find tool execution latency on a deterministic generated fixture.
python3 scripts/bench/run_bench.py --suite search --compare scripts/bench/baselines/v12.json

# Offline codemode multi-tool aggregation (CM1-CM4) and 1-turn codemode vs 10-turn serial comparison (CM5).
python3 scripts/bench/run_bench.py --suite codemode

# Offline 100-turn deterministic long-session KV-cache prefix monotonicity & PSS growth (Pike vs Pi).
python3 scripts/bench/run_bench.py --suite long

# Offline Waves 1-5 Pike-native features (daemon_attach concurrency/hydration, MediaBlobStore dedup, ExecutionPolicy, generate --json).
python3 scripts/bench/run_bench.py --suite host_features

# Core offline scenarios: process startup, 10/20-way host/RPC concurrency, abort cleanup.
python3 scripts/bench/run_bench.py --suite core

# Self-contained Coding Agent PK suite (K1-K4: bugfix, multi-file refactor, edit-test-fix, 3-turn host/rpc dev).
# Compares pike_default (6 tools) vs pi_default (4 tools) vs pi_aligned (+grep,+find) with alternating trial order.
python3 scripts/bench/run_bench.py --suite coding --pi-repo /home/lansy/Work/github/coding-agent/pi -- --trials 3

# Synthetic 10/20 MiB JSONL plus tool-boundary & codemode multi-tool live scenarios (supports --trials N for pass@k / pass^k).
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/opencode -- --only c2 --trials 3

# Harbor / Terminal-Bench pluggable agent adapters (symmetric Pike vs Pi):
# harbor run --dataset terminal-bench@2.0 --agent-import-path scripts.bench.harbor_pike_agent:PikeHarborAgent --model kimi-coding/kimi-for-coding
# PI_HARBOR_TOOLS=+grep,+find harbor run --dataset terminal-bench@2.0 --agent-import-path scripts.bench.harbor_pi_agent:PiHarborAgent --model kimi-coding/kimi-for-coding
# Run only the live codemode parity scenarios (C1-C3 7-arm Pike/Pi matrix + C4 multi-turn Script Store store/load):
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/opencode -- --only codemode --protocol openai_responses
# Run only the C4 multi-turn Script Store verification scenario:
python3 scripts/bench/run_bench.py --suite tools -- --only c4 --protocol openai_responses
```

`--suite all` runs `offline,tui,jsonl,daemon,search,codemode,core,tools` serially. For `all`, provide JSONL inputs through `PIKE_BENCH_JSONL_MANIFEST`; that JSON file is a list of `{ "id": "real_20mb", "src": "/path/to/file.jsonl" }` objects. Do not commit manifests containing private paths.

Each harness also supports direct execution and `--help`, for example:

```sh
python3 scripts/bench/bench_core.py --scenario x1 --help
python3 scripts/bench/bench_tools.py --only l1 --help
```

Core `s1`-`s3` and tools `t1`/`c1`-`c4` are agent/LLM comparisons rather than hermetic CI tests: they require provider configuration, may consume API quota, and `c1` expects the relevant opencode source tree via `--work-repo` (`c2`, `c3`, and `c4` use self-contained generated fixtures). Core's default `offline` scenario excludes them. Override the private provider/model/protocol with `PIKE_BENCH_PROVIDER`, `PIKE_BENCH_MODEL`, `PIKE_BENCH_THINKING`, and `PIKE_BENCH_PROTOCOL` (or `--protocol`, which updates only the isolated temp config copies) instead of editing the harnesses. For Pi (`1.10.0+`) codemode arms, `bench_tools.py` passes `-e builtin:codemode --tools +codemode` and writes per-arm `codemode.mode` (`"on"` / `"only"`) into the isolated temporary `pi-agent/settings.json`.

## Baseline comparison

`--compare` recursively compares shared numeric leaves in the selected suite output. Baseline metrics are lower-is-better. A result more than `--threshold-pct` (default 10%) and `--threshold-abs` above its baseline prints `REGRESSION` and exits 1; no shared metrics exits 2. Harness failures propagate their own nonzero status.

`baselines/v9.json` contains only Pike aggregate medians from the pre-suite v9 TUI and real-JSONL summaries. `baselines/v10.json` is the first baseline produced by these checked-in harnesses; `baselines/v11.json` updated TUI and JSONL medians; `baselines/v12.json` adds the offline cold-vs-`--daemon` warm-start (`daemon`) and native `grep`/`find` (`search`) suites alongside refreshed Phase 3 `tui` and `jsonl` medians (pre-ADR-0003/ADR-0007 historical snapshot; `daemon.modes.host` supersedes `daemon.modes.rpc`). All baselines contain aggregate medians only: no session content, individual runs, sample basenames, or local paths. Timing and PSS measurements remain host/kernel/load sensitive; use a controlled idle host and choose a suitable CI threshold.
