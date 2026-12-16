# Reference — Pike vs Pi benchmark

Read this before interpreting a result. The numbers at the bottom are a sanity check, not a target to reproduce.

## Scenario catalogue

| ID | What it measures | Where it runs |
|---|---|---|
| M0 | Binary size, `pike --version` cold start, test counts, six offline microbenchmarks | `scripts/bench_offline.py` (`--suite offline`) |
| X1 | 10×/20× concurrent `--mode host` (Pike) / `--mode rpc` (Pi) readiness and PSS | `scripts/bench/bench_core.py` (`--suite core`) |
| X2 | Blocked user `bash` abort latency (`run_user_bash`/`abort_user_bash` vs `bash`/`abort_bash`) and orphan-process cleanup | `scripts/bench/bench_core.py` |
| U1 | PTY cold-start first screen, idle RSS/PSS/threads/FDs | `scripts/bench/bench_tui.py` |
| U2 | Constant-rate SSE streaming at 200/400 tok/s, fullscreen and regular; ANSI bytes, sync frames, full clears, Self CPU, tail settle | `scripts/bench/bench_tui.py` |
| U3 | 20× `TIOCSWINSZ` + `SIGWINCH` resize storm on a 300-message history (v4 staged for Pike, v3 for Pi) | `scripts/bench/bench_tui.py` |
| U4 | 30-char keystroke echo latency/bytes, Ctrl+C clear, terminal teardown | `scripts/bench/bench_tui.py` |
| R20/R46/R139 | Cold load (`initialize` `metadata_only` / `get_state`) and full hydration (`get_history` / `get_messages`) on real 20.3 / 45.8 / 138.9 MB JSONL sessions (auto-converted to v4 for Pike) | `scripts/bench/bench_jsonl.py` (`--suite jsonl`) |
| D1 | Cold (`--no-daemon`) vs `--daemon=on` warm-start readiness latency and PSS (`-p`, `--mode json`, `--mode host`) | `scripts/bench/bench_daemon.py` (`--suite daemon`) |
| N1 | Native `grep`/`find` tool latency across 7 workloads on a deterministic 600-file + 180-ignored-file fixture | `scripts/bench/bench_search.py` (`--suite search`) |
| CM1–CM4 | Offline `codemode` multi-tool aggregation (`find`+`grep`+`read` join, 24-file concurrent `read` fan-out, `grep`+`read`+`edit`+`bash` verify pipeline, mixed missing-file/non-zero-exit error recovery) | `scripts/bench/bench_codemode.py` (`--suite codemode`) |
| CM5 | Offline 1-turn `codemode` (`find`+`grep`+8×`read`) vs 10-turn direct serial Host Protocol tool calls (turn count, `tool_exec_ms`, `turn_e2e_ms`) | `scripts/bench/bench_codemode.py` (`--suite codemode`) |
| L100 | Offline 100-turn deterministic tool-use loop: KV-cache prefix monotonicity (`system`/`tools` SHA-256 mutations == 0), PSS growth curve, Self CPU (Pike vs Pi) | `scripts/bench/bench_long_session.py` (`--suite long`) |
| HF1–HF3 | Offline Waves 1–5 Pike-native features: `daemon_attach` concurrency + `metadata_only`→`get_history` hydration, `MediaBlobStore` 1 MiB PNG dedup, `ExecutionPolicy` hot-switch, `pike generate --json` | `scripts/bench/bench_host_features.py` (`--suite host_features`) |
| HB | Containerized Terminal-Bench / Harbor pluggable agent adapters (`PikeHarborAgent` vs symmetric `PiHarborAgent`) | `scripts/bench/harbor_pike_agent.py`, `scripts/bench/harbor_pi_agent.py` |
| K1–K4 | Self-contained Coding PK suite (K1 bugfix LRU+TTL cache, K2 multi-file Money cents refactor, K3 4-failure edit-test-fix loop, K4 3-turn Host/RPC continuous dev + requirement change) with alternating arm order, hidden unittest graders, and four-quadrant scorecard | `scripts/bench/bench_coding.py` (`--suite coding`) |
| S1 | Cross-session T01 prompt-cache reuse in the same cwd (`opencode` fixture) | `scripts/bench/bench_core.py --scenario s1` |
| S2 | Worktree feature implementation (`parseDuration`) + hidden `bun test` (`opencode` fixture) | `scripts/bench/bench_core.py --scenario s2` |
| S3 | Three-turn continuous development (`--mode host` / `--mode rpc`, `opencode` fixture) | `scripts/bench/bench_core.py --scenario s3` |
| S4 | Representative codebase search + targeted edit + verification (manual / target-repo recipe) | manual Host-RPC driver, target repo worktree |
| T1 | Tool output spill boundaries (50 MB / 5 MB / 20 MB) | `scripts/bench/bench_tools.py --only t1` |
| C1 | ~54-file structured aggregation: 7 arms (`pike` default, `pike +codemode` unguided `on`, `pike +codemode` guided `on`, `pi` clean default, `pike --codemode-mode only`, `pi +codemode` `on`, `pi +codemode` `only`) | `scripts/bench/bench_tools.py --only c1` |
| C2 | Multi-tool read-only cross-reference (`find`+`grep`+`read`) on a deterministic 24-package fixture: 7 arms (same Pike/Pi parity matrix as C1) | `scripts/bench/bench_tools.py --only c2` |
| C3 | Multi-tool search → batch `edit` → `bash` verify on disposable per-arm fixtures (checks JSON + disk mutations): 7 arms (same Pike/Pi parity matrix as C1) | `scripts/bench/bench_tools.py --only c3` |
| C4 | Two-turn **Script Store** (`store`/`load`) reuse (`--mode host` / `--mode rpc`) on a deterministic 24-package fixture: Turn 1 scans & persists `pkg_index` with compact output (≤300 chars); Turn 2 derives 6 metrics via `load("pkg_index")` with zero file/shell re-scanning (4 arms: Pike/Pi × `on`/`only`) | `scripts/bench/bench_tools.py --only c4` |
| F1–F5 | Daily C++ development on FTXUI: source location, feature + hidden GTest, bug fix, 3-turn dev, 42-file aggregation (manual target-repo recipe) | manual Host-RPC driver, FTXUI worktree |
| AP20 | 20 agent tasks through `--mode agents` vs 20 `--mode host` processes | loopback SSE harness, `pike::agents::AgentPool` |

For live scenarios, pin `pi/magpie/opencode-go/deepseek-v4.1-flash` with thinking `high` (or the active model the user approved), align isolated Pike and Pi configs to the same wire protocol, use byte-identical prompts, and run each arm in its own disposable worktree from the same base commit.

## Interpretation rules

- **Lower is better** for bytes, CPU, PSS, turns, latency, and tool errors. `--compare` assumes this for every numeric leaf.
- **Total resize bytes can lie**: an arm that drops frames writes less. Compare bytes per rendered frame alongside frames rendered.
- **Peak vs steady PSS** answer different questions. A transient spike matters for OOM; steady PSS matters for long sessions. Report both.
- **Daemon arm accounting**: report client PSS/CPU and resident daemon PSS/CPU separately, and check `pike daemon status --json` `requests_handled` before/after each run so silent `auto` fallback cannot masquerade as warm routing.
- **Default tool exposure & codemode arms**: Pike defaults to 6 coding tools (`read`, `bash`, `edit`, `write`, `grep`, `find`; `bash` uses Pi's `{ command, timeout? }` schema with no default timeout) with `codemode` opt-in (`default_active = false`). Pi's out-of-the-box `DEFAULT_TOOL_NAMES` is 4 tools (`read`, `bash`, `edit`, `write`), with `grep`/`find` opt-in via `--tools +grep,+find`. For fair Coding PK (`--suite coding`), always compare Pike against both `pi_default` (out-of-the-box 4 tools) and `pi_aligned` (`--tools +grep,+find`, 6 tools) so native search availability is separated from agent-loop/edit quality. Rotate arm order across trials (`k >= 3`) to avoid upstream KV-cache order bias, and keep `codemode` off for default comparisons unless running `--suite codemode`, `--include-codemode`, or `C1`–`C4`.
- **Self CPU excludes child work.** Compilation and test subprocess CPU belong to the tool, not the harness; subtract or report separately. Linux `/proc/<pid>/stat` ticks at `10 ms` (`HZ=100`), so `0.0 ms` means `< 10 ms`.
- **Three repeats, median.** TUI byte counts occasionally shift one frame with host load; a single run is not evidence.
- **Cache hit needs two numbers.** Fresh-cwd and same-cwd hits differ; report both, note whether a warmup primed the static prefix before S1, and note that the provider may cap or route prefix reuse independently of byte-identical prefixes.
- **Wire-protocol alignment.** Align Pike and Pi to the same wire protocol (e.g. `/v1/responses` via `--protocol openai_responses` / `PIKE_BENCH_PROTOCOL=openai_responses` for Codex/OpenAI Freeform Lark grammar, or `/v1/messages`) when comparing live TTFT, syntax-error rates, and cache hit %. `bench_tools.py` rewrites only its isolated `/tmp/pike-bench-tools-*` copies and never mutates `~/.config/pike/config.json` or `~/.pi/agent/models.json`. `system_suffix` keeps the static prefix byte-identical on Anthropic; OpenAI Chat/Responses and Gemini append it after the system instructions.
- **Cost has two meanings on opencode-go.** `usage.cost: 0` is the real prepaid-plan charge; `usage.opencode.list_cost` (or catalog pricing) is the list-price equivalent. Pike reports both; do not relabel the zero as missing.

## Pitfalls already hit

- Pi 1.8.0 crashes in its footer (`addUsageToTotals` reading undefined `input`) on a synthetic history whose assistant records lack a `usage` block. The checked-in TUI harness now emits one.
- Pike in an isolated HOME needs a configured provider even for offline session load; `bench_jsonl.py` writes a dummy `pike-agent/config.json` and sets `BENCH_API_KEY` for that reason.
- **ADR-0001 daemon bypass**: `PIKE_MOCK_SSE`, `PIKE_MOCK_SSE_DIR`, `PIKE_TRACE`, `--api-key`, mismatched `--agent-dir`, and local resource overrides bypass the daemon (`auto` falls back locally; `on` fails fast). Offline daemon benchmarks must route against a local loopback HTTP/SSE server wired via temporary `config.json`.
- **Isolated `--agent-dir` dynamic model discovery**: `DaemonServer` opens sessions with `prepare_exec_catalog = false` (preserving `EventLoop::RunUntil` non-reentrancy). A brand-new `--agent-dir` whose `config.json` relies on `/v1/models` discovery without inline `models` needs one `pike --agent-dir <dir> --list-models` call before `pike daemon start` to populate `model-catalog-cache.json`.
- Under concurrent builds, `TuiSessionTest`'s byte-threshold assertion can flake once; rerun before treating it as a regression.
- An earlier runner compared only shared metrics, so failed runs with null values looked clean. It now exits 3 on `all_ok: false`.
- **Protocol & JSONL version parity (ADR-0003 / ADR-0007)**: Pike removed `--mode rpc` in favor of versioned snake_case **Host Protocol** (`--mode host`, `initialize` / `submit_prompt` / `get_history` / `run_user_bash` / `abort_user_bash`, and `snapshot`/`patch` frames in `--mode json`), and strictly requires JSONL v4 session headers (`version: 4`). The harnesses handle this transparently via `scripts/bench/pike_protocol.py` (driving Pike via `--mode host`, Pi via `--mode rpc`, and staging v3→v4 converted session fixtures for Pike while leaving originals untouched).
- `baselines/v13.json` is the latest checked-in Host Protocol v1 baseline (covering `tui`, `daemon` (`host`), `search`, `codemode`, `long`, and `host_features`); `baselines/v12.json` is the pre-ADR-0003/ADR-0007 historical snapshot (still used for `jsonl` real-sample comparisons); `v9`–`v11` are earlier snapshots.
- Scripted loopback evidence (turn reduction from tool discovery) is deterministic but is not a live-model result. Say which one a number came from.
- **Capability vs reliability on live runs**: For stochastic live coding tasks, a single run is noisy; when budget allows (`k >= 3`), report both `pass@k` (at least one pass) and `pass^k` (all `k` runs pass) alongside per-task token cost and cache collapse count.

## v12 sanity numbers

Measured on `integration/spec-113` (`f887113` / `813e777`), release `2.95 MiB`, gate `140/140` cases and `58,174` assertions (`pi 1.8.0` reference where applicable).

| Axis | Pike | Pi |
|---|---:|---:|
| Binary size | 2.95 MiB | 305.8 MB |
| Default `-p` system prompt + tool schemas | 5,786 B (6 tools, `codemode` off) | 5,657 B (4 tools) / 7,505 B (6 tools) |
| TUI U1 cold start | 6.06 ms | 440 ms (v10) |
| Fullscreen 200 tok/s ANSI / Self CPU | 96.1 KB / 245 ms | 1,011 KB (v10) |
| Fullscreen 400 tok/s ANSI / Self CPU | 72.5 KB / 175 ms | 864 KB / 1,445 ms (v10) |
| Keystroke bytes/key / echo p50 | 40.7 B / 0.26 ms | 179.7 B (v10) |
| 20.3 / 45.8 / 138.9 MB JSONL cold load | 21.1 / 33.2 / 30.8 ms | 854 ms on 138.9 MB (v10) |
| 20.3 / 45.8 / 138.9 MB JSONL peak PSS | 39.7 / 10.1 / 8.76 MB | 406 MB on 138.9 MB (v10) |
| `-p` cold vs `--daemon` warm (offline) | 7.75 ms / 6.12 MB → 5.04 ms / 2.15 MB client (+6.24 MB daemon) | 272–325 ms / ~123 MiB (live) |
| `--mode host` (was `rpc`) ready cold vs `--daemon` warm | 5.67 ms → 4.12 ms / 2.12 MB client (+5.88 MB daemon) | 281.4 ms / 115–122 MiB (live, `--mode rpc`) |
| Native `grep` / `find` tool exec (offline) | 0.89–8.32 ms (`grep`) / 1.50–2.84 ms (`find`) | 9.2–23.5 ms via `bash` `rg` (live) |
| Live per-tool median (`read` / `edit` / `bash`) | 0.32–0.45 / 0.23–0.25 / 5.17–5.95 ms | 6.32 / 8.16 / 13.56 ms |

Known open gaps: upstream provider KV-cache routing variance on single live runs, larger total resize bytes because Pike renders all 20 resize frames, and live-model turn-count sampling noise.
