# Performance benchmarks

Run these Linux benchmarks on demand from the repository root. The [runner](run_bench.py) selects the suites and writes their summaries under `build/bench/` by default. The normal verification gate runs separately.

## Choose a suite

```sh
python3 scripts/bench/run_bench.py --help
python3 scripts/bench/bench_core.py --help
python3 scripts/bench/bench_tools.py --help
python3 scripts/bench/bench_coding.py --help
```

Use `--pike-bin` to override `build/release/pike`. For comparisons, supply `--pi-bin` or `--pi-repo /path/to/pi`. Record the commits, build modes and Pi flavor with the results. Pass harness-specific arguments after `--`.

## Start offline

With a release build available, run the offline suite or measure the terminal with a synthetic history.

```sh
python3 scripts/bench/run_bench.py --suite offline -- --no-build
python3 scripts/bench/run_bench.py --suite tui --compare scripts/bench/baselines/v12.json
```

To measure a real history, choose a file you are authorized to use. The JSONL harness stages temporary copies and checks the originals. Treat both the samples and any paths in a manifest as private.

```sh
python3 scripts/bench/run_bench.py --suite jsonl -- --sample real_20mb=/path/to/history.jsonl
```

## Live comparisons

**Live runs can use provider credentials, send project content to a model and consume quota.** Some harnesses copy provider configuration into temporary profiles. Use dedicated test accounts and a disposable workspace. Check the selected scenarios before starting.

The default `core` scenario is offline. Its `s1`–`s3` scenarios, the live `tools` scenarios and the `coding` suite require configured providers. Consult the [coding comparison setup](bench_coding.py) for the current arms. It distinguishes Pike's default selection from a run with Codemode disabled. Compare the right tool sets when interpreting results.

```sh
python3 scripts/bench/run_bench.py --suite coding --pi-repo /path/to/pi -- --trials 3
python3 scripts/bench/run_bench.py --suite tools --work-repo /path/to/workspace -- --only c2 --trials 3
```

`--suite all` selects every suite in runner order, including live comparisons. It stops on failure. Supply `PIKE_BENCH_JSONL_MANIFEST` for the JSONL inputs. The manifest is a JSON array of objects such as `{ "id": "real_20mb", "src": "/path/to/history.jsonl" }`.

## Interpret a comparison

By default, `pike` disables process dumping at startup so other same-user processes cannot read its memory. External process samplers therefore cannot read `/proc/<pid>/smaps_rollup` or list `/proc/<pid>/fd` for a protected `pike`: PSS samples report `None` and FD counts report `0` (CPU from `stat` and RSS from `status` still work). When PSS or FD-count metrics matter, pass `--pike-bin` a binary configured with `-DPIKE_PROCESS_DUMPABLE=ON` (see [process memory and environment](../../docs/usage.md#process-memory-and-environment)).

`--compare` compares shared numeric metrics against a baseline, treating smaller values as better. A result above both `--threshold-pct` and `--threshold-abs` prints `REGRESSION` and exits 1. No shared metrics exits 2. A reported incomplete run exits 3. Harness failures propagate their own exit status.

Use an idle machine and match the kernel, workload, build and provider settings. Timing and proportional set size depend on the host and its load. Check which metrics overlap before drawing conclusions from an older baseline.
