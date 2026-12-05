# Reference — Pike vs Pi benchmark

Read this before interpreting a result. The numbers at the bottom are a sanity check, not a target to reproduce.

## Scenario catalogue

| ID | What it measures | Where it runs |
|---|---|---|
| M0 | Binary size, `pike --version` cold start, test counts, six offline microbenchmarks | `scripts/bench_offline.py` (`--suite offline`) |
| X1 | 10×/20× concurrent `--mode rpc` readiness and PSS | `scripts/bench/bench_core.py` (`--suite core`) |
| X2 | Blocked `bash` abort latency and orphan-process cleanup | `scripts/bench/bench_core.py` |
| U1 | PTY cold-start first screen, idle RSS/PSS/threads/FDs | `scripts/bench/bench_tui.py` |
| U2 | Constant-rate SSE streaming at 200/400 tok/s, fullscreen and regular; ANSI bytes, sync frames, full clears, Self CPU, tail settle | `scripts/bench/bench_tui.py` |
| U3 | 20× `TIOCSWINSZ` + `SIGWINCH` resize storm on a 300-message history | `scripts/bench/bench_tui.py` |
| U4 | 30-char keystroke echo latency/bytes, Ctrl+C clear, terminal teardown | `scripts/bench/bench_tui.py` |
| R20/R46/R139 | Cold load and `get_messages` on real 20.3 / 45.8 / 138.9 MB JSONL sessions | `scripts/bench/bench_jsonl.py` (`--suite jsonl`) |
| S1 | Cross-session T01 prompt-cache reuse in the same cwd | live RPC driver, target repo worktree |
| S3 | Three-turn RPC continuous development, including a fresh worktree | live RPC driver, target repo worktree |
| T1 | Tool output spill boundaries (50 MB / 5 MB / 20 MB) | live RPC driver, isolated config |
| C1 | ~54-file structured aggregation, guided vs plain prompt | live RPC driver, target repo |
| F1–F5 | Daily C++ development on FTXUI: source location, feature + hidden GTest, bug fix, 3-turn RPC dev, 42-file aggregation | live RPC driver, FTXUI worktree |
| AP20 | 20 agent tasks through `--mode agents` vs 20 `--mode rpc` processes | loopback SSE harness, `pike::agents::AgentPool` |

For live scenarios, pin `pi/magpie/opencode-go/deepseek-v4.1-flash` with thinking `high` (or the model the user named), use identical prompts, and run each arm in its own disposable worktree from the same base commit.

## Interpretation rules

- **Lower is better** for bytes, CPU, PSS, turns, latency, and tool errors. `--compare` assumes this for every numeric leaf.
- **Total resize bytes can lie**: an arm that drops frames writes less. Compare bytes per rendered frame alongside frames rendered.
- **Peak vs steady PSS** answer different questions. A transient spike matters for OOM; steady PSS matters for long sessions. Report both.
- **Self CPU excludes child work.** Compilation and test subprocess CPU belong to the tool, not the harness; subtract or report separately.
- **Three repeats, median.** TUI byte counts occasionally shift one frame with host load; a single run is not evidence.
- **Cache hit needs two numbers.** Fresh-cwd and same-cwd hits differ; report both, and note that the provider may cap prefix reuse independently of byte-identical prefixes.
- **Wire-protocol scope.** `system_suffix` keeps the static prefix byte-identical only on Anthropic. OpenAI Chat/Responses and Gemini append it after the system instructions.
- **Cost has two meanings on opencode-go.** `usage.cost: 0` is the real prepaid-plan charge; `usage.opencode.list_cost` (or catalog pricing) is the list-price equivalent. Pike reports both; do not relabel the zero as missing.

## Pitfalls already hit

- Pi 1.8.0 crashes in its footer (`addUsageToTotals` reading undefined `input`) on a synthetic history whose assistant records lack a `usage` block. The checked-in TUI harness now emits one.
- Pike in an isolated HOME needs a configured provider even for offline session load; `bench_jsonl.py` writes a dummy `pike-agent/config.json` and sets `BENCH_API_KEY` for that reason.
- Under concurrent builds, `TuiSessionTest`'s byte-threshold assertion can flake once; rerun before treating it as a regression.
- An earlier runner compared only shared metrics, so failed runs with null values looked clean. It now exits 3 on `all_ok: false`.
- `baselines/v9.json` came from the scratch harness with different HOME/provider isolation; `baselines/v10.json` is the first baseline from the checked-in harnesses. Prefer v10 for CI.
- Scripted loopback evidence (turn reduction from tool discovery) is deterministic but is not a live-model result. Say which one a number came from.

## v10 sanity numbers

Measured on `integration/crush-pi @ 4a3dbf1`, release 2.80 MiB, gate 124/124 cases and 54,135 assertions.

| Axis | Pike | Pi |
|---|---:|---:|
| Binary size | 2.80 MiB | 305.8 MB |
| Cold start | 6.9 ms | 440 ms |
| Fullscreen 200 tok/s ANSI | 177 KB | 1,011 KB |
| Fullscreen 400 tok/s ANSI | 130 KB | 864 KB |
| Fullscreen 400 tok/s Self CPU | 280 ms | 1,445 ms |
| Keystroke bytes/key | 47.7 B | 179.7 B |
| 138.9 MB JSONL cold load / peak PSS | 115 ms / 17.6 MB | 854 ms / 406 MB |
| 20-agent task peak PSS / startup | 8.7 MB / 25.8 ms | 1,367 MB / 2,054 ms (Pi historical) |
| Default grep/find, 3 search tasks | 6 turns | 9 turns (Pike before) |

Known open gaps at that commit: fresh-cwd prompt cache 76.5% versus the 85% target, byte-identical prefix only on Anthropic, larger total resize bytes because Pike renders all 20 frames, and sampling noise in live-model turn counts.
