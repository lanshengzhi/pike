"""Self-tests for the lightweight benchmark runner (no benchmark subprocesses)."""

from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

try:
    from bench import run_bench
except ImportError:  # Running from the repository root rather than unittest discovery.
    from scripts.bench import run_bench


class ParseArgsTest(unittest.TestCase):
    def test_suite_and_forwarded_args(self):
        args = run_bench.parse_args(["--suite", "tui", "--", "--history-jsonl", "fixture.jsonl"])
        self.assertEqual(args.suite, "tui")
        self.assertEqual(args.harness_args, ["--history-jsonl", "fixture.jsonl"])
        self.assertEqual(args.threshold_pct, 10.0)

    def test_all_and_thresholds(self):
        args = run_bench.parse_args(["--suite", "all", "--threshold-pct", "2.5", "--threshold-abs", "3"])
        self.assertEqual(args.suite, "all")
        self.assertEqual(args.threshold_pct, 2.5)
        self.assertEqual(args.threshold_abs, 3.0)

    def test_negative_threshold_is_rejected(self):
        with self.assertRaises(SystemExit):
            run_bench.parse_args(["--suite", "core", "--threshold-pct", "-1"])

    def test_default_paths_are_repo_relative(self):
        args = run_bench.parse_args(["--suite", "offline"])
        self.assertEqual(Path(args.pike_bin), run_bench.REPO_ROOT / "build" / "release" / "pike")

    def test_daemon_search_and_codemode_suites_dispatch_to_scripts(self):
        for suite, script_name in (
            ("daemon", "bench_daemon.py"),
            ("search", "bench_search.py"),
            ("codemode", "bench_codemode.py"),
            ("long", "bench_long_session.py"),
            ("host_features", "bench_host_features.py"),
        ):
            args = run_bench.parse_args(["--suite", suite, "--", "--repeats", "3"])
            self.assertEqual(args.suite, suite)
            cmd, summary_path = run_bench.suite_command(suite, args, Path("/tmp/out"))
            self.assertEqual(Path(cmd[1]).name, script_name)
            self.assertEqual(summary_path, Path("/tmp/out/summary.json"))
            self.assertIn("--repeats", cmd)
            self.assertIn("3", cmd)


class BaselineComparisonTest(unittest.TestCase):
    def test_improvement_and_change_within_threshold_pass(self):
        current = {"tui": {"stream": {"bytes": 109, "cpu": 80}, "ok": True}}
        baseline = {"tui": {"stream": {"bytes": 100, "cpu": 100}, "ok": False}}
        compared, regressions = run_bench.compare_metrics(current, baseline, threshold_pct=10)
        self.assertEqual(compared, 2)
        self.assertEqual(regressions, [])

    def test_regression_above_threshold_reports_metric(self):
        current = {"tui": {"stream": {"bytes": 111}}}
        baseline = {"tui": {"stream": {"bytes": 100}}}
        compared, regressions = run_bench.compare_metrics(current, baseline, threshold_pct=10)
        self.assertEqual(compared, 1)
        self.assertEqual(len(regressions), 1)
        self.assertEqual(regressions[0].metric, "tui.stream.bytes")
        self.assertAlmostEqual(regressions[0].change_pct, 11.0)
        self.assertIn("REGRESSION", run_bench.format_comparison(compared, regressions))

    def test_absolute_threshold_handles_zero_baseline(self):
        compared, regressions = run_bench.compare_metrics({"x": 2}, {"x": 0}, threshold_abs=2)
        self.assertEqual((compared, regressions), (1, []))
        _, regressions = run_bench.compare_metrics({"x": 3}, {"x": 0}, threshold_abs=2)
        self.assertEqual(len(regressions), 1)

    def test_missing_current_metrics_are_not_comparisons(self):
        compared, regressions = run_bench.compare_metrics({"other": 5}, {"tui": {"bytes": 100}})
        self.assertEqual(compared, 0)
        self.assertEqual(regressions, [])

    def test_v9_baseline_is_aggregate_only_and_complete(self):
        path = Path(__file__).parent / "baselines" / "v9.json"
        raw = path.read_text(encoding="utf-8")
        self.assertNotIn("/home/", raw)
        self.assertNotIn("runs", raw)
        baseline = json.loads(raw)
        numbers = run_bench.flatten_numbers(baseline)
        self.assertGreaterEqual(len(numbers), 14)  # schema version plus 13 performance medians
        self.assertEqual(numbers["tui.u2_streaming.200_tok_s.pike.median.total_ansi_bytes"], 176289.5)
        self.assertEqual(numbers["jsonl.samples.real_139mb.profiles.pike.median.peak_pss_mb"], 17.48)

    def test_v12_baseline_is_aggregate_only_and_complete(self):
        path = Path(__file__).parent / "baselines" / "v12.json"
        raw = path.read_text(encoding="utf-8")
        for forbidden in ("/home/", "/tmp/", "runs", "source_basename", ".jsonl"):
            self.assertNotIn(forbidden, raw)
        baseline = json.loads(raw)
        self.assertEqual(baseline["schema_version"], 3)
        for suite in ("tui", "jsonl", "daemon", "search"):
            self.assertIn(suite, baseline)

        numbers = run_bench.flatten_numbers(baseline)
        # TUI + JSONL (17) + daemon (19) + search (14) + schema_version (1)
        self.assertGreaterEqual(len(numbers), 45)
        for sample in ("real_20mb", "real_46mb", "real_139mb"):
            self.assertIn(f"jsonl.samples.{sample}.profiles.pike.median.cold_load_ready_ms", numbers)
            self.assertIn(f"jsonl.samples.{sample}.profiles.pike.median.peak_pss_mb", numbers)
        for mode in ("print", "json", "rpc"):
            cold_ms = numbers[f"daemon.modes.{mode}.cold.median.end_to_end_ms"]
            warm_ms = numbers[f"daemon.modes.{mode}.daemon_warm.median.end_to_end_ms"]
            self.assertLess(warm_ms, cold_ms)
            self.assertGreater(numbers[f"daemon.modes.{mode}.daemon_warm.median.daemon_pss_mb"], 0.0)
        for case in ("grep_literal", "grep_regex", "grep_glob_filtered", "grep_limit_100",
                     "find_ext", "find_nested_glob", "find_all"):
            self.assertGreater(numbers[f"search.cases.{case}.median.tool_exec_ms"], 0.0)
            self.assertGreater(numbers[f"search.cases.{case}.median.turn_e2e_ms"], 0.0)

        compared, regressions = run_bench.compare_metrics(baseline, baseline, threshold_pct=10.0)
        self.assertEqual(compared, len(numbers))
        self.assertEqual(regressions, [])

    def test_v13_baseline_is_aggregate_only_and_complete(self):
        path = Path(__file__).parent / "baselines" / "v13.json"
        raw = path.read_text(encoding="utf-8")
        for forbidden in ("/home/", "/tmp/", "runs", "source_basename", ".jsonl"):
            self.assertNotIn(forbidden, raw)
        baseline = json.loads(raw)
        self.assertEqual(baseline["schema_version"], 4)
        for suite in ("tui", "daemon", "search", "codemode", "long", "host_features"):
            self.assertIn(suite, baseline)
        numbers = run_bench.flatten_numbers(baseline)
        self.assertGreaterEqual(len(numbers), 55)
        for mode in ("print", "json", "host"):
            self.assertLess(
                numbers[f"daemon.modes.{mode}.daemon_warm.median.end_to_end_ms"],
                numbers[f"daemon.modes.{mode}.cold.median.end_to_end_ms"],
            )
        self.assertEqual(numbers["long.profiles.pike.kv_cache.prefix_mutations"], 0.0)
        self.assertEqual(numbers["host_features.media_blob_and_policy.dedup_blob_count"], 1.0)
        compared, regressions = run_bench.compare_metrics(baseline, baseline, threshold_pct=10.0)
        self.assertEqual(compared, len(numbers))
        self.assertEqual(regressions, [])

    def test_comparison_file_can_be_loaded(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "baseline.json"
            path.write_text(json.dumps({"tui": {"cold_ms": 10}}), encoding="utf-8")
            loaded = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(loaded["tui"]["cold_ms"], 10)


class DaemonBenchUnitTest(unittest.TestCase):
    def test_anthropic_text_sse_and_loopback_server(self):
        import urllib.request
        try:
            from bench import bench_daemon
        except ImportError:
            from scripts.bench import bench_daemon

        payload = bench_daemon.build_anthropic_text_sse("bench-ok")
        text = payload.decode("utf-8")
        self.assertIn("event: message_start\n", text)
        self.assertIn('"text_delta"', text)
        self.assertIn('"bench-ok"', text)
        self.assertIn("event: message_stop\n", text)

        server = bench_daemon.LoopbackAnthropicServer()
        try:
            req = urllib.request.Request(
                f"{server.base_url}/v1/messages",
                data=b'{"messages":[{"role":"user","content":"hi"}]}',
                headers={"Content-Type": "application/json"},
                method="POST",
            )
            with urllib.request.urlopen(req, timeout=5) as resp:
                self.assertEqual(resp.status, 200)
                self.assertIn("text/event-stream", resp.headers.get("Content-Type", ""))
                body = resp.read()
            self.assertEqual(body, payload)
            self.assertEqual(server.request_count, 1)
        finally:
            server.close()

    def test_aggregate_mode_runs_tracks_medians_and_invalid_runs(self):
        try:
            from bench import bench_daemon
        except ImportError:
            from scripts.bench import bench_daemon

        ok_runs = [
            {"ok": True, "end_to_end_ms": 10.0, "peak_pss_mb": 8.0},
            {"ok": True, "end_to_end_ms": 14.0, "peak_pss_mb": 9.0},
            {"ok": True, "end_to_end_ms": 12.0, "peak_pss_mb": 8.5},
        ]
        agg = bench_daemon.aggregate_mode_runs(ok_runs, ("end_to_end_ms", "peak_pss_mb"))
        self.assertTrue(agg["all_ok"])
        self.assertEqual(agg["repeats"], 3)
        self.assertEqual(agg["median"]["end_to_end_ms"], 12.0)
        self.assertEqual(agg["median"]["peak_pss_mb"], 8.5)
        self.assertFalse(run_bench.has_invalid_runs(agg))

        bad_runs = [*ok_runs[:2], {"ok": False, "end_to_end_ms": 99.0, "peak_pss_mb": None}]
        agg_bad = bench_daemon.aggregate_mode_runs(bad_runs, ("end_to_end_ms", "peak_pss_mb"))
        self.assertFalse(agg_bad["all_ok"])
        self.assertTrue(run_bench.has_invalid_runs(agg_bad))


class SearchBenchUnitTest(unittest.TestCase):
    def test_generate_fixture_repo_is_deterministic_and_self_contained(self):
        try:
            from bench import bench_search
        except ImportError:
            from scripts.bench import bench_search

        with tempfile.TemporaryDirectory() as tmp1, tempfile.TemporaryDirectory() as tmp2:
            r1 = Path(tmp1) / "repo"
            r2 = Path(tmp2) / "repo"
            meta1 = bench_search.generate_fixture_repo(r1)
            meta2 = bench_search.generate_fixture_repo(r2)
            self.assertEqual(meta1, meta2)
            self.assertGreater(meta1["tracked_files"], 100)
            self.assertGreater(meta1["ignored_files"], 50)
            self.assertTrue((r1 / ".gitignore").is_file())
            files1 = sorted(str(p.relative_to(r1)) for p in r1.rglob("*") if p.is_file())
            files2 = sorted(str(p.relative_to(r2)) for p in r2.rglob("*") if p.is_file())
            self.assertEqual(files1, files2)

    def test_anthropic_tool_use_sse_and_output_verifier(self):
        try:
            from bench import bench_search
        except ImportError:
            from scripts.bench import bench_search

        payload = bench_search.build_anthropic_tool_use_sse(
            "tu_1", "grep", {"pattern": "PIKE_SEARCH_NEEDLE_LITERAL", "literal": True}
        ).decode("utf-8")
        self.assertIn('"type":"tool_use"', payload)
        self.assertIn('"name":"grep"', payload)
        self.assertIn('"input_json_delta"', payload)
        self.assertIn('"stop_reason":"tool_use"', payload)

        case = bench_search.SEARCH_CASES["grep_literal"]
        good_output = "\n".join(
            f"packages/pkg_{i:02d}/src/mod_00.cpp:10: // PIKE_SEARCH_NEEDLE_LITERAL"
            for i in range(case["min_lines"])
        )
        self.assertTrue(bench_search.verify_tool_output(case, good_output, is_error=False))
        self.assertFalse(bench_search.verify_tool_output(case, good_output, is_error=True))
        self.assertFalse(bench_search.verify_tool_output(case, "", is_error=False))
        leaked = good_output + "\nbuild/decoy_00.cpp:1: PIKE_SEARCH_NEEDLE_LITERAL"
        self.assertFalse(bench_search.verify_tool_output(case, leaked, is_error=False))


class CodemodeBenchUnitTest(unittest.TestCase):
    def test_codemode_verifiers_and_direct_serial_steps(self):
        try:
            from bench import bench_codemode
        except ImportError:
            from scripts.bench import bench_codemode

        cm1_ok = json.dumps({
            "total_headers": 24 * 8,
            "sentinel_headers": 16,
            "total_lines": 160,
            "first_path": "packages/pkg_00/include/mod_00.hpp",
            "last_path": "packages/pkg_15/include/mod_00.hpp",
        })
        self.assertTrue(bench_codemode.verify_codemode_output("cm1_find_grep_read_join", cm1_ok, is_error=False))
        self.assertFalse(bench_codemode.verify_codemode_output("cm1_find_grep_read_join", cm1_ok, is_error=True))
        self.assertFalse(
            bench_codemode.verify_codemode_output(
                "cm1_find_grep_read_join", cm1_ok + "\nbuild/leak.hpp", is_error=False
            )
        )

        cm3_ok = json.dumps({
            "matched_before": 4,
            "edited": 4,
            "bash_exit": 0,
            "bash_count": 4,
            "verified_after": 4,
        })
        self.assertTrue(bench_codemode.verify_codemode_output("cm3_search_edit_verify", cm3_ok, is_error=False))

        cm4_ok = json.dumps({
            "found_ts": 4,
            "missing_caught": True,
            "valid_lines": 4,
            "bash_exit": 7,
            "bash_has_warn": True,
        })
        self.assertTrue(bench_codemode.verify_codemode_output("cm4_mixed_error_recovery", cm4_ok, is_error=False))

        steps = bench_codemode.build_direct_serial_steps()
        self.assertEqual(len(steps), 10)
        self.assertEqual([s[0] for s in steps[:3]], ["find", "grep", "read"])

    def test_tools_c2_and_c3_scoring_on_generated_fixture(self):
        try:
            from bench import bench_search, bench_tools
        except ImportError:
            from scripts.bench import bench_search, bench_tools

        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            bench_search.generate_fixture_repo(repo)

            gt = bench_tools.compute_c2_ground_truth(repo)
            self.assertEqual(gt["total_hpp_files"], 192)
            self.assertEqual(len(gt["sentinel_packages"]), 16)
            self.assertEqual(gt["needle_cpp_count"], 12)
            self.assertEqual(len(gt["alpha_handler_packages"]), 9)
            self.assertGreater(gt["pkg_00_total_lines"], 1000)

            ans_c2 = f"```json\n{json.dumps(gt)}\n```"
            sc2 = bench_tools.score_c2_answer(ans_c2, gt)
            self.assertEqual(sc2["score"], "5/5")
            self.assertEqual(sc2["score_pct"], 100.0)

            for pkg in bench_tools.C3_TARGET_PACKAGES:
                readme = repo / "packages" / pkg / "README.md"
                readme.write_text(readme.read_text(encoding="utf-8") + f"VERIFIED_TAG: {pkg}\n", encoding="utf-8")
            ans_c3 = json.dumps({
                "edited_files": [f"packages/{p}/README.md" for p in bench_tools.C3_TARGET_PACKAGES],
                "verified_count": 4,
            })
            sc3 = bench_tools.score_c3_answer(f"```json\n{ans_c3}\n```", repo)
            self.assertEqual(sc3["score"], "4/4")
            self.assertEqual(sc3["score_pct"], 100.0)

    def test_build_codemode_arms_covers_pike_and_pi_parity_matrix(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        arms = bench_tools.build_codemode_arms("C1", "BASE_PROMPT", "\nGUIDED")
        by_id = {arm.arm_id: arm for arm in arms}
        self.assertEqual(
            [arm.arm_id for arm in arms],
            [
                "C1_arm1_pike_default",
                "C1_arm2_pike_codemode_unguided",
                "C1_arm3_pike_codemode_guided",
                "C1_arm4_pi_clean_default",
                "C1_arm5_pike_codemode_only",
                "C1_arm6_pi_codemode_on",
                "C1_arm7_pi_codemode_only",
            ],
        )

        # Pike arms
        self.assertEqual(by_id["C1_arm1_pike_default"].profile, "pike")
        self.assertEqual(by_id["C1_arm1_pike_default"].extra_args, [])
        self.assertIsNone(by_id["C1_arm1_pike_default"].pi_settings)
        self.assertEqual(by_id["C1_arm1_pike_default"].codemode_mode, "off")

        self.assertEqual(by_id["C1_arm2_pike_codemode_unguided"].profile, "pike")
        self.assertEqual(
            by_id["C1_arm2_pike_codemode_unguided"].extra_args,
            ["--tools", "+codemode", "--codemode-mode", "on"],
        )
        self.assertEqual(by_id["C1_arm2_pike_codemode_unguided"].prompt, "BASE_PROMPT")
        self.assertFalse(by_id["C1_arm2_pike_codemode_unguided"].guided)

        self.assertEqual(by_id["C1_arm3_pike_codemode_guided"].prompt, "BASE_PROMPT\nGUIDED")
        self.assertTrue(by_id["C1_arm3_pike_codemode_guided"].guided)
        self.assertEqual(
            by_id["C1_arm3_pike_codemode_guided"].extra_args,
            ["--tools", "+codemode", "--codemode-mode", "on"],
        )

        self.assertEqual(by_id["C1_arm5_pike_codemode_only"].profile, "pike")
        self.assertEqual(
            by_id["C1_arm5_pike_codemode_only"].extra_args,
            ["--codemode-mode", "only"],
        )
        self.assertEqual(by_id["C1_arm5_pike_codemode_only"].codemode_mode, "only")
        self.assertEqual(by_id["C1_arm5_pike_codemode_only"].prompt, "BASE_PROMPT")

        # Pi arms
        self.assertEqual(by_id["C1_arm4_pi_clean_default"].profile, "pi_clean")
        self.assertEqual(by_id["C1_arm4_pi_clean_default"].extra_args, [])
        self.assertIsNone(by_id["C1_arm4_pi_clean_default"].pi_settings)

        self.assertEqual(by_id["C1_arm6_pi_codemode_on"].profile, "pi_clean")
        self.assertEqual(
            by_id["C1_arm6_pi_codemode_on"].extra_args,
            ["-e", "builtin:codemode", "--tools", "+codemode"],
        )
        self.assertEqual(by_id["C1_arm6_pi_codemode_on"].pi_settings, {"codemode": {"mode": "on"}})
        self.assertEqual(by_id["C1_arm6_pi_codemode_on"].codemode_mode, "on")
        self.assertFalse(by_id["C1_arm6_pi_codemode_on"].guided)

        self.assertEqual(by_id["C1_arm7_pi_codemode_only"].profile, "pi_clean")
        self.assertEqual(
            by_id["C1_arm7_pi_codemode_only"].extra_args,
            ["-e", "builtin:codemode", "--tools", "+codemode"],
        )
        self.assertEqual(by_id["C1_arm7_pi_codemode_only"].pi_settings, {"codemode": {"mode": "only"}})
        self.assertEqual(by_id["C1_arm7_pi_codemode_only"].codemode_mode, "only")
        self.assertFalse(by_id["C1_arm7_pi_codemode_only"].guided)

    def test_apply_pi_agent_settings_writes_updates_and_clears_cleanly(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        with tempfile.TemporaryDirectory() as tmp:
            agent_dir = Path(tmp) / "pi-agent"
            settings_path = agent_dir / "settings.json"

            bench_tools.apply_pi_agent_settings(agent_dir, {"codemode": {"mode": "only"}})
            self.assertTrue(settings_path.is_file())
            self.assertEqual(json.loads(settings_path.read_text(encoding="utf-8")), {"codemode": {"mode": "only"}})

            bench_tools.apply_pi_agent_settings(agent_dir, {"codemode": {"mode": "on"}})
            self.assertEqual(json.loads(settings_path.read_text(encoding="utf-8")), {"codemode": {"mode": "on"}})

            bench_tools.apply_pi_agent_settings(agent_dir, None)
            self.assertFalse(settings_path.exists())

    def test_seed_isolated_provider_configs_aligns_protocol_without_mutating_home(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        with tempfile.TemporaryDirectory() as tmp:
            fake_home = Path(tmp) / "home_src"
            tmp_root = Path(tmp) / "isolated"
            (fake_home / ".config" / "pike").mkdir(parents=True)
            (fake_home / ".pi" / "agent").mkdir(parents=True)

            orig_pike_cfg = {
                "providers": {
                    "magpie": {
                        "base_url": "http://127.0.0.1:3425/v1",
                        "protocol": "openai_chat_completions",
                    }
                }
            }
            orig_pi_models = {
                "providers": {
                    "magpie": {
                        "api": "openai-completions",
                        "models": [
                            {"id": "codex/gpt-6-luna", "api": "openai-completions"},
                            {"id": "other/model"},
                        ],
                    }
                }
            }
            pike_src = fake_home / ".config" / "pike" / "config.json"
            pi_src = fake_home / ".pi" / "agent" / "models.json"
            pike_src.write_text(json.dumps(orig_pike_cfg), encoding="utf-8")
            pi_src.write_text(json.dumps(orig_pi_models), encoding="utf-8")

            bench_tools.seed_isolated_provider_configs(
                fake_home,
                tmp_root,
                provider="magpie",
                model="codex/gpt-6-luna",
                protocol_override="openai_responses",
            )

            # Source home files remain untouched.
            self.assertEqual(json.loads(pike_src.read_text(encoding="utf-8")), orig_pike_cfg)
            self.assertEqual(json.loads(pi_src.read_text(encoding="utf-8")), orig_pi_models)

            # Isolated copies are aligned to openai_responses / openai-responses.
            iso_pike = json.loads((tmp_root / "pike-agent" / "config.json").read_text(encoding="utf-8"))
            iso_xdg = json.loads((tmp_root / "home" / ".config" / "pike" / "config.json").read_text(encoding="utf-8"))
            iso_pi = json.loads((tmp_root / "pi-agent" / "models.json").read_text(encoding="utf-8"))
            self.assertEqual(iso_pike["providers"]["magpie"]["protocol"], "openai_responses")
            self.assertEqual(iso_xdg["providers"]["magpie"]["protocol"], "openai_responses")
            self.assertEqual(iso_pi["providers"]["magpie"]["models"][0]["api"], "openai-responses")

            protocols = bench_tools.resolve_effective_protocols(tmp_root, "magpie", "codex/gpt-6-luna")
            self.assertEqual(
                protocols,
                {"pike_protocol": "openai_responses", "pi_protocol": "openai-responses"},
            )

    def test_summarize_codemode_arm_metrics_and_trigger_rates(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        def make_arm_result(
            *,
            profile: str,
            codemode_mode: str,
            guided: bool,
            tool_calls: dict[str, int],
            tool_errors: int = 0,
            codemode_errors: int = 0,
            score_pct: float = 100.0,
            wall_s: float = 5.0,
            turns: int = 2,
            peak_pss_mb: float = 12.5,
        ) -> dict:
            return {
                "profile": profile,
                "codemode_mode": codemode_mode,
                "guided": guided,
                "rc": 0,
                "wall_s": wall_s,
                "proc": {"self_peak_pss_mb": peak_pss_mb, "self_peak_rss_mb": peak_pss_mb + 2.0},
                "agent": {
                    "turns": turns,
                    "tool_calls_by_name": tool_calls,
                    "tool_errors": tool_errors,
                    "tool_errors_by_name": {"codemode": codemode_errors} if codemode_errors else {},
                    "tokens": {
                        "input": 1000,
                        "output": 200,
                        "cache_read": 4000,
                        "total": 5200,
                        "cache_hit_pct": 80.0,
                        "steady_cache_hit_pct": 90.0,
                    },
                },
                "accuracy": {"score": "5/5", "score_pct": score_pct},
            }

        pike_on_triggered = make_arm_result(
            profile="pike", codemode_mode="on", guided=False, tool_calls={"codemode": 1}
        )
        m = bench_tools.summarize_codemode_arm_metrics(pike_on_triggered)
        self.assertTrue(m["codemode_triggered"])
        self.assertEqual(m["codemode_calls"], 1)
        self.assertEqual(m["codemode_errors"], 0)
        self.assertEqual(m["accuracy_pct"], 100.0)
        self.assertEqual(m["cache_hit_pct"], 80.0)
        self.assertEqual(m["peak_pss_mb"], 12.5)

        scenarios = {
            "C1": {
                "arms": {
                    "C1_arm2_pike_codemode_unguided": pike_on_triggered,
                    "C1_arm5_pike_codemode_only": make_arm_result(
                        profile="pike", codemode_mode="only", guided=False, tool_calls={"codemode": 1}
                    ),
                    "C1_arm6_pi_codemode_on": make_arm_result(
                        profile="pi_clean", codemode_mode="on", guided=False, tool_calls={"bash": 2}
                    ),
                    "C1_arm7_pi_codemode_only": make_arm_result(
                        profile="pi_clean", codemode_mode="only", guided=False, tool_calls={"codemode": 1}
                    ),
                }
            },
            "C2": {
                "arms": {
                    "C2_arm2_pike_codemode_unguided": make_arm_result(
                        profile="pike", codemode_mode="on", guided=False, tool_calls={"bash": 1}
                    ),
                    "C2_arm5_pike_codemode_only": make_arm_result(
                        profile="pike", codemode_mode="only", guided=False, tool_calls={"codemode": 1}
                    ),
                    "C2_arm6_pi_codemode_on": make_arm_result(
                        profile="pi_clean", codemode_mode="on", guided=False, tool_calls={"codemode": 1}
                    ),
                    "C2_arm7_pi_codemode_only": make_arm_result(
                        profile="pi_clean", codemode_mode="only", guided=False, tool_calls={"codemode": 1}
                    ),
                }
            },
        }
        rates = bench_tools.summarize_codemode_trigger_rates(scenarios)
        self.assertEqual(rates["pike_unguided_on"], {"triggered": 1, "total": 2, "rate_pct": 50.0})
        self.assertEqual(rates["pike_only"], {"triggered": 2, "total": 2, "rate_pct": 100.0})
        self.assertEqual(rates["pi_unguided_on"], {"triggered": 1, "total": 2, "rate_pct": 50.0})
        self.assertEqual(rates["pi_only"], {"triggered": 2, "total": 2, "rate_pct": 100.0})

    def test_c4_script_store_ground_truth_arms_jsonl_and_scoring(self):
        try:
            from bench import bench_search, bench_tools
        except ImportError:
            from scripts.bench import bench_search, bench_tools

        args = bench_tools.parse_args(["--only", "c4", "--protocol", "openai_responses"])
        self.assertEqual(args.only, "c4")
        self.assertEqual(args.protocol, "openai_responses")

        arms = bench_tools.build_c4_arms()
        self.assertEqual(
            [a.arm_id for a in arms],
            [
                "C4_arm1_pike_codemode_on",
                "C4_arm2_pike_codemode_only",
                "C4_arm3_pi_codemode_on",
                "C4_arm4_pi_codemode_only",
            ],
        )
        self.assertEqual(arms[1].extra_args, ["--codemode-mode", "only"])
        self.assertEqual(arms[3].extra_args, ["-e", "builtin:codemode", "--tools", "+codemode"])
        self.assertEqual(arms[3].pi_settings, {"codemode": {"mode": "only"}})

        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            bench_search.generate_fixture_repo(repo)
            gt = bench_tools.compute_c4_ground_truth(repo)
            self.assertEqual(gt["total_packages"], 24)
            self.assertEqual(len(gt["top3_packages_by_lines"]), 3)
            self.assertGreater(gt["total_lines_all_packages"], 20_000)
            self.assertGreater(len(gt["both_sentinel_and_alpha_packages"]), 0)
            self.assertGreater(gt["sentinel_only_count"], 0)

            pike_sess = Path(tmp) / "pike.jsonl"
            pike_sess.write_text(
                json.dumps({"type": "session", "id": "s1"}) + "\n"
                + json.dumps({"type": "codemode_store", "id": "e1", "writes": {"pkg_index": "[1,2,3]"}}) + "\n",
                encoding="utf-8",
            )
            pi_sess = Path(tmp) / "pi.jsonl"
            pi_sess.write_text(
                json.dumps({"type": "session", "id": "s2"}) + "\n"
                + json.dumps({
                    "type": "custom",
                    "customType": "codemode-store",
                    "data": {"set": {"pkg_index": [1, 2, 3]}, "delete": []},
                }) + "\n",
                encoding="utf-8",
            )
            empty_sess = Path(tmp) / "empty.jsonl"
            empty_sess.write_text(json.dumps({"type": "session", "id": "s3"}) + "\n", encoding="utf-8")

            self.assertTrue(bench_tools.session_has_codemode_store_key(pike_sess, "pkg_index"))
            self.assertTrue(bench_tools.session_has_codemode_store_key(pi_sess, "pkg_index"))
            self.assertFalse(bench_tools.session_has_codemode_store_key(empty_sess, "pkg_index"))

            t1_agent = {
                "tool_calls_by_name": {"codemode": 1},
                "tool_records": [
                    {"name": "codemode", "is_error": False, "uses_store": True, "uses_load": False, "uses_nested_fs_tools": True}
                ],
            }
            t2_agent_ok = {
                "tool_calls_by_name": {"codemode": 1},
                "tool_records": [
                    {"name": "codemode", "is_error": False, "uses_store": False, "uses_load": True, "uses_nested_fs_tools": False}
                ],
            }
            ans_t2 = f"```json\n{json.dumps({'loaded_from_store': True, **gt})}\n```"
            sc_ok = bench_tools.score_c4_run(t1_agent, "STORED: 24 packages", t2_agent_ok, ans_t2, gt, pike_sess)
            self.assertEqual(sc_ok["score"], "10/10")
            self.assertEqual(sc_ok["score_pct"], 100.0)

            # Bloated turn 1 output must fail turn1_compact_output.
            sc_bloat = bench_tools.score_c4_run(t1_agent, "x" * 400, t2_agent_ok, ans_t2, gt, pike_sess)
            self.assertFalse(sc_bloat["turn1_compact_output"])
            self.assertEqual(sc_bloat["score"], "9/10")

            # Turn 2 re-scanning via tools.read must fail turn2_loaded_without_rescan.
            t2_agent_rescan = {
                "tool_calls_by_name": {"codemode": 1},
                "tool_records": [
                    {"name": "codemode", "is_error": False, "uses_store": False, "uses_load": True, "uses_nested_fs_tools": True}
                ],
            }
            sc_rescan = bench_tools.score_c4_run(t1_agent, "STORED: 24 packages", t2_agent_rescan, ans_t2, gt, pike_sess)
            self.assertFalse(sc_rescan["turn2_loaded_without_rescan"])
            self.assertEqual(sc_rescan["score"], "9/10")

    def test_parse_jsonl_events_detects_codemode_store_load_and_nested_fs_calls(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        events = [
            (0.1, {"type": "turn_start"}),
            (
                0.2,
                {
                    "type": "tool_execution_start",
                    "toolCallId": "tc1",
                    "toolName": "codemode",
                    "args": {"code": 'const r = await tools.find({ pattern: "*.hpp" }); store("pkg_index", [r]); return 1;'},
                },
            ),
            (
                0.3,
                {
                    "type": "tool_execution_end",
                    "toolCallId": "tc1",
                    "toolName": "codemode",
                    "isError": False,
                    "result": {"content": [{"type": "text", "text": "1"}]},
                },
            ),
            (
                0.4,
                {
                    "type": "tool_execution_start",
                    "toolCallId": "tc2",
                    "toolName": "codemode",
                    "args": {"code": 'const idx = load("pkg_index"); return { total: idx.length };'},
                },
            ),
            (
                0.5,
                {
                    "type": "tool_execution_end",
                    "toolCallId": "tc2",
                    "toolName": "codemode",
                    "isError": False,
                    "result": {"content": [{"type": "text", "text": '{"total":1}'}]},
                },
            ),
        ]
        parsed = bench_tools.parse_jsonl_events(events)
        self.assertEqual(len(parsed["tool_records"]), 2)
        r1, r2 = parsed["tool_records"]
        self.assertTrue(r1["uses_store"])
        self.assertFalse(r1["uses_load"])
        self.assertTrue(r1["uses_nested_fs_tools"])
        self.assertFalse(r2["uses_store"])
        self.assertTrue(r2["uses_load"])
        self.assertFalse(r2["uses_nested_fs_tools"])

    def test_parse_jsonl_events_separates_nested_codemode_tool_events(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        events = [
            (0.1, {"type": "turn_start"}),
            (
                0.2,
                {
                    "type": "tool_execution_start",
                    "toolCallId": "cm_1",
                    "toolName": "codemode",
                    "args": {"code": 'await tools.bash({ command: "echo hi" });'},
                },
            ),
            (
                0.25,
                {
                    "type": "tool_execution_start",
                    "toolCallId": "nested_bash_1",
                    "toolName": "bash",
                    "args": {"command": "echo hi"},
                },
            ),
            (
                0.3,
                {
                    "type": "tool_execution_end",
                    "toolCallId": "nested_bash_1",
                    "toolName": "bash",
                    "isError": True,
                    "result": {"content": [{"type": "text", "text": "err"}]},
                },
            ),
            (
                0.4,
                {
                    "type": "tool_execution_end",
                    "toolCallId": "cm_1",
                    "toolName": "codemode",
                    "isError": False,
                    "result": {"content": [{"type": "text", "text": "ok"}]},
                },
            ),
        ]
        parsed = bench_tools.parse_jsonl_events(events)
        # Top-level counts reflect only top-level model tool calls (matches Pike).
        self.assertEqual(parsed["tool_calls_by_name"], {"codemode": 1})
        self.assertEqual(parsed["total_tool_calls"], 1)
        self.assertEqual(parsed["tool_errors"], 0)
        # Nested calls emitted by Pi are preserved separately.
        self.assertEqual(parsed["nested_tool_calls_by_name"], {"bash": 1})
        self.assertEqual(parsed["nested_tool_errors"], 1)

    def test_common_args_and_find_session_jsonl_support_session_dir(self):
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            orig_tmp_root = bench_tools.TMP_ROOT
            bench_tools.TMP_ROOT = tmp_path
            try:
                sdir = tmp_path / "sessions" / "c4_arm"
                pike_cmd = bench_tools.common_args("pike", "rpc", no_session=False, session_dir=str(sdir))
                pi_cmd = bench_tools.common_args("pi_clean", "rpc", no_session=False, session_dir=str(sdir))
                self.assertEqual(pike_cmd[pike_cmd.index("--mode") + 1], "host")
                self.assertEqual(pi_cmd[pi_cmd.index("--mode") + 1], "rpc")
                self.assertIn("--session-dir", pike_cmd)
                self.assertIn(str(sdir), pike_cmd)
                self.assertNotIn("--no-session", pike_cmd)
                self.assertIn("--session-dir", pi_cmd)
                self.assertIn(str(sdir), pi_cmd)
                self.assertNotIn("--no-session", pi_cmd)

                nested = sdir / "--cwd--"
                nested.mkdir(parents=True)
                sess_file = nested / "2026-12-07_abc.jsonl"
                sess_file.write_text(json.dumps({"type": "session", "id": "abc"}) + "\n", encoding="utf-8")
                self.assertEqual(bench_tools.find_session_jsonl(sdir), sess_file)
            finally:
                bench_tools.TMP_ROOT = orig_tmp_root

    def test_run_rpc_multi_turn_scenario_delegates_to_bench_core(self):
        from unittest import mock
        try:
            from bench import bench_tools
        except ImportError:
            from scripts.bench import bench_tools

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            sdir = tmp_path / "sessions" / "c4_arm"
            sdir.mkdir(parents=True)
            sess_file = sdir / "2026-12-07_abc.jsonl"
            sess_file.write_text(json.dumps({"type": "session", "id": "abc"}) + "\n", encoding="utf-8")
            orig_tmp_root = bench_tools.TMP_ROOT
            bench_tools.TMP_ROOT = tmp_path
            try:
                fake_core_result = {
                    "scenario": "c4_arm1",
                    "profile": "pike",
                    "ok_init": True,
                    "rpc_ready_ms": 12.3,
                    "rc": 0,
                    "timed_out": False,
                    "total_wall_s": 1.5,
                    "proc": {"self_peak_pss_mb": 9.2},
                    "idle_checkpoints": [],
                    "turns": [
                        {
                            "user_turn": 1,
                            "completed": True,
                            "wall_s": 0.7,
                            "answer_chars": 5,
                            "answer_path": str(tmp_path / "t1.md"),
                            "self_cpu_ms": 1.0,
                            "child_cpu_ms": 0.0,
                            "agent": {"turns": 1},
                        }
                    ],
                    "overall_agent": {"turns": 1},
                    "stderr_len": 0,
                    "log_path": str(tmp_path / "c4_arm1.jsonl"),
                }
                with mock.patch.object(
                    bench_tools, "_run_rpc_multiturn_core", return_value=fake_core_result
                ) as mocked:
                    out = bench_tools.run_rpc_multi_turn_scenario(
                        scenario_id="c4_arm1",
                        profile="pike",
                        prompts=["p1"],
                        cwd=str(tmp_path),
                        session_dir=sdir,
                        timeout_per_turn_s=60,
                        extra_args=["--tools", "+codemode"],
                    )
                mocked.assert_called_once()
                kwargs = mocked.call_args.kwargs
                self.assertEqual(kwargs["session_dir"], sdir)
                self.assertEqual(kwargs["file_stem"], "c4_arm1")
                self.assertIs(kwargs["event_parser"], bench_tools.parse_jsonl_events)
                self.assertFalse(kwargs["record_idle_checkpoints"])
                self.assertIn("--tools", kwargs["cmd"])
                self.assertIn("+codemode", kwargs["cmd"])
                self.assertEqual(kwargs["cmd"][kwargs["cmd"].index("--mode") + 1], "host")
                self.assertEqual(out["ready_ok"], True)
                self.assertEqual(out["ready_ms"], 12.3)
                self.assertEqual(out["wall_s"], 1.5)
                self.assertEqual(out["session_path"], str(sess_file))
                self.assertEqual(out["agent"], {"turns": 1})
                self.assertEqual(len(out["turns"]), 1)
                self.assertEqual(out["turns"][0]["answer_chars"], 5)
            finally:
                bench_tools.TMP_ROOT = orig_tmp_root


class PikeProtocolAdapterTest(unittest.TestCase):
    def test_parse_agent_events_supports_pike_host_protocol_patches(self):
        try:
            from bench import bench_core, bench_tools
        except ImportError:
            from scripts.bench import bench_core, bench_tools

        codemode_details = json.dumps({
            "script_stop": "completed",
            "wall_time_ms": 42,
            "nested_calls_total": 2,
            "nested_calls_ok": 1,
            "nested_calls_failed": 1,
            "nested_calls_cancelled": 0,
            "calls": [
                {"id": 1, "name": "find", "args_preview": "{}", "status": "ok"},
                {"id": 2, "name": "bash", "args_preview": "{}", "status": "error"},
            ],
        })
        events = [
            (0.05, {"type": "event", "event": "patch", "patch": {"kind": "prompt_admitted", "prompt": "hi"}}),
            (0.10, {"type": "event", "event": "patch", "patch": {"kind": "assistant_reasoning_delta", "text": "think"}}),
            (0.15, {"type": "event", "event": "patch", "patch": {"kind": "assistant_tool_call_delta", "name": "codemode"}}),
            (
                0.20,
                {
                    "type": "event",
                    "event": "patch",
                    "patch": {
                        "kind": "record_appended",
                        "record": {
                            "type": "assistant",
                            "stop_reason": "tool_calls",
                            "usage": {
                                "input": 100,
                                "output": 20,
                                "cache_read": 900,
                                "cache_write": 0,
                                "total_tokens": 1020,
                                "cost": {"total": 0.002},
                            },
                        },
                    },
                },
            ),
            (
                0.22,
                {
                    "type": "event",
                    "event": "patch",
                    "patch": {
                        "kind": "tool_started",
                        "tool": {
                            "tool_call_id": "tc_1",
                            "tool_name": "codemode",
                            "arguments_json": json.dumps({"code": 'await tools.find({}); store("pkg_index", [1]);'}),
                            "running": True,
                        },
                    },
                },
            ),
            (
                0.32,
                {
                    "type": "event",
                    "event": "patch",
                    "patch": {
                        "kind": "tool_completed",
                        "tool_call_id": "tc_1",
                        "record": {
                            "type": "tool_result",
                            "tool_call_id": "tc_1",
                            "tool_name": "codemode",
                            "arguments_json": json.dumps({"code": 'await tools.find({}); store("pkg_index", [1]);'}),
                            "success": True,
                            "content": "done",
                            "details_json": codemode_details,
                        },
                    },
                },
            ),
            (0.35, {"type": "event", "event": "patch", "patch": {"kind": "assistant_text_delta", "text": "All done."}}),
            (
                0.40,
                {
                    "type": "event",
                    "event": "patch",
                    "patch": {
                        "kind": "record_appended",
                        "record": {
                            "type": "assistant",
                            "text": "All done.",
                            "stop_reason": "stop",
                            "usage": {
                                "input": 50,
                                "output": 10,
                                "cache_read": 950,
                                "cache_write": 0,
                                "total_tokens": 1010,
                                "cost": {"total": 0.001},
                            },
                        },
                    },
                },
            ),
            (0.41, {"type": "event", "event": "patch", "patch": {"kind": "run_finished", "outcome": "completed", "finish_reason": "stop"}}),
        ]

        detailed = bench_tools.parse_jsonl_events(events)
        self.assertEqual(detailed["turns"], 2)
        self.assertEqual(detailed["total_tool_calls"], 1)
        self.assertEqual(detailed["tool_calls_by_name"], {"codemode": 1})
        self.assertEqual(detailed["nested_tool_calls_by_name"], {"find": 1, "bash": 1})
        self.assertEqual(detailed["nested_tool_errors"], 1)
        self.assertEqual(detailed["tool_errors"], 0)
        self.assertEqual(detailed["tokens"]["input"], 150)
        self.assertEqual(detailed["tokens"]["cache_read"], 1850)
        self.assertEqual(detailed["final_text"], "All done.")
        self.assertEqual(detailed["stop_reason"], "stop")
        self.assertTrue(detailed["tool_records"][0]["uses_store"])
        self.assertTrue(detailed["tool_records"][0]["uses_nested_fs_tools"])

        core = bench_core.parse_jsonl_events(events)
        self.assertEqual(core["turns"], 2)
        self.assertEqual(core["tokens"]["t01_cache_hit_pct"], 90.0)
        self.assertEqual(core["tokens"]["steady_cache_hit_pct"], 95.0)
        self.assertEqual(core["tokens"]["in_session_cache_collapses"], 0)

    def test_convert_pi_v3_jsonl_to_pike_v4_and_extract_messages(self):
        try:
            from bench import pike_protocol
        except ImportError:
            from scripts.bench import pike_protocol

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "pi_v3.jsonl"
            dst = Path(tmp) / "pike_v4.jsonl"
            v3_lines = [
                {"type": "session", "version": 3, "id": "sid-1", "timestamp": "2026-01-01T00:00:00.000Z", "cwd": "/tmp/ws"},
                {
                    "type": "message",
                    "id": "e1",
                    "parentId": None,
                    "timestamp": "2026-01-01T00:00:01.000Z",
                    "message": {"role": "user", "content": [{"type": "text", "text": "hello"}], "timestamp": 1000},
                },
                {
                    "type": "message",
                    "id": "e2",
                    "parentId": "e1",
                    "timestamp": "2026-01-01T00:00:02.000Z",
                    "message": {
                        "role": "assistant",
                        "content": [
                            {"type": "thinking", "thinking": "hmm"},
                            {"type": "toolCall", "id": "c1", "name": "read", "arguments": {"path": "a.txt"}},
                        ],
                        "usage": {"input": 10, "output": 5, "cacheRead": 20, "cacheWrite": 0, "totalTokens": 35},
                        "stopReason": "toolUse",
                        "timestamp": 2000,
                    },
                },
                {
                    "type": "message",
                    "id": "e3",
                    "parentId": "e2",
                    "timestamp": "2026-01-01T00:00:03.000Z",
                    "message": {
                        "role": "toolResult",
                        "toolCallId": "c1",
                        "toolName": "read",
                        "content": [{"type": "text", "text": "line1"}],
                        "isError": False,
                        "timestamp": 3000,
                    },
                },
            ]
            src.write_text("\n".join(json.dumps(x) for x in v3_lines) + "\n", encoding="utf-8")

            info = pike_protocol.convert_pi_v3_jsonl_to_pike_v4(src, dst)
            self.assertTrue(info["converted"])
            self.assertEqual(info["lines"], 4)
            self.assertTrue(pike_protocol.is_pike_v4_session_file(dst))

            out_rows = [json.loads(ln) for ln in dst.read_text(encoding="utf-8").splitlines()]
            self.assertEqual(out_rows[0]["version"], 4)
            self.assertEqual(out_rows[1]["type"], "user")
            self.assertEqual(out_rows[1]["parent_id"], None)
            self.assertEqual(out_rows[2]["type"], "assistant")
            self.assertEqual(out_rows[2]["stop_reason"], "tool_calls")
            self.assertEqual(out_rows[2]["usage"]["cache_read"], 20)
            self.assertEqual(out_rows[3]["type"], "tool_result")
            self.assertEqual(out_rows[3]["tool_call_id"], "c1")
            self.assertTrue(out_rows[3]["success"])

            total, counts = pike_protocol.extract_pike_history_messages({"records": out_rows[1:]})
            self.assertEqual(total, 3)
            self.assertEqual(counts, {"assistant": 1, "tool_result": 1, "user": 1})

    def test_pass_at_k_pass_pow_k_effective_cost_and_harbor_adapter(self):
        try:
            from bench import harbor_pike_agent, pike_protocol
        except ImportError:
            from scripts.bench import harbor_pike_agent, pike_protocol

        self.assertEqual(pike_protocol.compute_pass_at_k(3, 3, 3), 1.0)
        self.assertEqual(pike_protocol.compute_pass_pow_k(3, 3, 3), 1.0)
        self.assertAlmostEqual(pike_protocol.compute_pass_at_k(3, 2, 1), 0.6667, places=4)
        self.assertEqual(pike_protocol.compute_pass_at_k(3, 2, 3), 1.0)
        self.assertAlmostEqual(pike_protocol.compute_pass_pow_k(3, 2, 3), 0.2963, places=4)

        cost = pike_protocol.compute_effective_cost_usd(
            {"input": 100_000, "output": 10_000, "cache_read": 1_000_000, "cache_write": 0},
            provider="kimi-coding",
            model="kimi-for-coding",
        )
        # 0.1*0.95 + 0.01*4.0 + 1.0*0.19 = 0.095 + 0.04 + 0.19 = 0.325
        self.assertAlmostEqual(cost, 0.325, places=6)

        agent = harbor_pike_agent.PikeHarborAgent()
        cmds = agent.create_run_agent_commands("fix test")
        self.assertEqual(len(cmds), 1)
        cmd_str = cmds[0]["command"] if isinstance(cmds[0], dict) else cmds[0].command
        self.assertIn("--mode json", cmd_str)
        self.assertIn("kimi-for-coding", cmd_str)

        ndjson = "\n".join([
            json.dumps({
                "type": "event",
                "event": "patch",
                "patch": {
                    "kind": "record_appended",
                    "record": {
                        "type": "assistant",
                        "text": "fixed",
                        "stop_reason": "stop",
                        "usage": {"input": 1000, "output": 200, "cache_read": 5000, "cache_write": 0, "total_tokens": 6200},
                    },
                },
            }),
        ])
        traj = harbor_pike_agent.parse_pike_json_trajectory(
            ndjson, provider="kimi-coding", model="kimi-for-coding"
        )
        self.assertEqual(traj["turns"], 1)
        self.assertEqual(traj["n_cache_tokens"], 5000)
        self.assertEqual(traj["final_text"], "fixed")
        self.assertGreater(traj["effective_cost_usd"], 0.0)


class CodingBenchAndPiRepoTest(unittest.TestCase):
    def test_resolve_pi_target_for_local_repo_flavors_and_runner_forwarding(self):
        try:
            from bench import common as bench_common
        except ImportError:
            from scripts.bench import common as bench_common

        with tempfile.TemporaryDirectory(prefix="pike-pi-repo-test-") as td:
            repo = Path(td)
            pkg_dist = repo / "packages" / "coding-agent" / "dist"
            (pkg_dist / "bundle").mkdir(parents=True)
            node_cli = pkg_dist / "bundle" / "cli.js"
            node_cli.write_text("#!/usr/bin/env node\nconsole.log('pi');\n", encoding="utf-8")
            bun_bin = pkg_dist / "pi"
            bun_bin.write_bytes(b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 32)

            resolved_node, meta_node = bench_common.resolve_pi_target("pi", pi_repo=str(repo), pi_flavor="node")
            self.assertEqual(resolved_node, str(node_cli.resolve()))
            self.assertEqual(meta_node["pi_flavor"], "node-bundle")
            self.assertEqual(meta_node["pi_repo"], str(repo.resolve()))

            resolved_bun, meta_bun = bench_common.resolve_pi_target("pi", pi_repo=str(repo), pi_flavor="bun")
            self.assertEqual(resolved_bun, str(bun_bin.resolve()))
            self.assertEqual(meta_bun["pi_flavor"], "bun-binary")

            resolved_auto, meta_auto = bench_common.resolve_pi_target("pi", pi_repo=str(repo), pi_flavor="auto")
            self.assertEqual(resolved_auto, str(node_cli.resolve()))
            self.assertEqual(meta_auto["pi_flavor"], "node-bundle")

            bun_bin.unlink()
            with self.assertRaises(FileNotFoundError):
                bench_common.resolve_pi_target("pi", pi_repo=str(repo), pi_flavor="bun")

            args = run_bench.parse_args(
                ["--suite", "coding", "--pi-repo", str(repo), "--pi-flavor", "node", "--", "--trials", "3"]
            )
            cmd, _ = run_bench.suite_command("coding", args, Path(td) / "out")
            self.assertIn("bench_coding.py", cmd[1])
            self.assertIn("--pi-repo", cmd)
            self.assertIn(str(repo), cmd)
            self.assertIn("--pi-flavor", cmd)
            self.assertIn("node", cmd)
            self.assertEqual(cmd[-2:], ["--trials", "3"])

    def test_harbor_pi_agent_command_and_trajectory_parsing(self):
        try:
            from bench import harbor_pi_agent
        except ImportError:
            from scripts.bench import harbor_pi_agent

        cmd_default = harbor_pi_agent.build_pi_harbor_command(
            pi_bin="/usr/local/bin/pi",
            provider="kimi-coding",
            model="kimi-for-coding",
            thinking="high",
            prompt="fix bug",
        )
        self.assertNotIn("--tools", cmd_default)
        self.assertIn("--mode", cmd_default)
        self.assertIn("json", cmd_default)

        cmd_aligned = harbor_pi_agent.build_pi_harbor_command(
            pi_bin="/usr/local/bin/pi",
            provider="kimi-coding",
            model="kimi-for-coding",
            thinking="high",
            prompt="fix bug",
            tools="+grep,+find",
        )
        self.assertIn("--tools", cmd_aligned)
        self.assertIn("+grep,+find", cmd_aligned)

        pi_ndjson = "\n".join([
            json.dumps({"type": "turn_start"}),
            json.dumps({
                "type": "turn_end",
                "message": {
                    "role": "assistant",
                    "content": [{"type": "text", "text": "done"}],
                    "stopReason": "stop",
                    "usage": {"input": 2000, "output": 300, "cacheRead": 8000, "cacheWrite": 0},
                },
            }),
        ])
        traj = harbor_pi_agent.parse_pi_json_trajectory(
            pi_ndjson, provider="kimi-coding", model="kimi-for-coding"
        )
        self.assertEqual(traj["turns"], 1)
        self.assertEqual(traj["n_input_tokens"], 2000)
        self.assertEqual(traj["n_cache_tokens"], 8000)
        self.assertEqual(traj["final_text"], "done")
        self.assertGreater(traj["effective_cost_usd"], 0.0)

        agent = harbor_pi_agent.PiHarborAgent()
        cmds = agent.create_run_agent_commands("fix test")
        self.assertEqual(len(cmds), 1)
        cmd_str = cmds[0]["command"] if isinstance(cmds[0], dict) else cmds[0].command
        self.assertIn("--mode json", cmd_str)
        self.assertIn("pi_events.jsonl", cmd_str)

    def test_coding_arms_rotation_fixtures_and_four_quadrant_scorecard(self):
        try:
            from bench import bench_coding
        except ImportError:
            from scripts.bench import bench_coding

        arms_default = bench_coding.build_coding_arms()
        self.assertEqual(
            [a.arm_id for a in arms_default],
            ["pike_default", "pike_6tools", "pi_default", "pi_aligned"],
        )
        self.assertEqual(arms_default[0].extra_args, ())
        self.assertIn("codemode", arms_default[0].tools_desc)
        self.assertEqual(arms_default[1].extra_args, ("--tools", "-codemode"))
        self.assertIn("+grep,+find", arms_default[3].extra_args)

        arms_cm = bench_coding.build_coding_arms(include_codemode=True)
        self.assertEqual(
            [a.arm_id for a in arms_cm],
            ["pike_default", "pike_6tools", "pi_default", "pi_aligned", "pi_codemode"],
        )
        # Backward-compatible arm filter alias: pike_codemode -> pike_default
        arms_alias = bench_coding.build_coding_arms(include_codemode=True, arm_filter="pike_codemode,pi_codemode")
        self.assertEqual([a.arm_id for a in arms_alias], ["pike_default", "pi_codemode"])

        # Trial order alternation rotates the arm sequence cleanly
        rot0 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 0)]
        rot1 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 1)]
        rot2 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 2)]
        self.assertEqual(rot0, ["pike_default", "pike_6tools", "pi_default", "pi_aligned"])
        self.assertEqual(rot1, ["pike_6tools", "pi_default", "pi_aligned", "pike_default"])
        self.assertEqual(rot2, ["pi_default", "pi_aligned", "pike_default", "pike_6tools"])

        # All 4 self-contained fixtures materialize cleanly and fail their hidden graders initially
        with tempfile.TemporaryDirectory(prefix="pike-coding-fixtures-") as td:
            for tid in ("K1", "K2", "K3", "K4"):
                repo_dir = bench_coding.materialize_coding_fixture(tid, Path(td) / tid)
                grade = bench_coding.grade_coding_workspace(tid, repo_dir)
                self.assertFalse(grade["passed"], f"{tid} unfixed fixture should not pass hidden grader")
                self.assertNotEqual(grade["hidden_tests_rc"], 0, f"{tid} hidden tests should fail before fix")
                if tid == "K3":
                    self.assertNotEqual(grade["own_tests_rc"], 0, "K3 ships with failing own tests")
                else:
                    self.assertEqual(grade["own_tests_rc"], 0, f"{tid} baseline own tests should pass initially")

        # Four-quadrant scorecard + strict paired accounting with a blocked pair
        def _fake_run(passed: bool, *, infra_error: bool = False, turns: int = 4, edits: int = 2, edit_errs: int = 0, cost: float = 0.05):
            return {
                "rc": 1 if infra_error else 0,
                "infra_error": infra_error,
                "wall_s": 12.0,
                "accuracy": {"passed": passed, "score_pct": 100.0 if passed else 0.0},
                "agent": {
                    "turns": turns,
                    "total_tool_calls": 6,
                    "tool_errors": edit_errs,
                    "edit_calls": edits,
                    "edit_errors": edit_errs,
                    "ttft_ms": 400.0,
                    "tokens": {"cache_hit_pct": 85.0, "in_session_cache_collapses": 0},
                },
                "proc": {"self_cpu_ms": 20.0, "self_peak_pss_mb": 10.0},
                "effective_cost_usd": cost,
            }

        trials_by_task = {
            "K1": {
                "pike_default": [_fake_run(True, turns=3, edits=2, edit_errs=0, cost=0.04), _fake_run(True, cost=0.06)],
                "pi_aligned": [_fake_run(False, turns=6, edits=4, edit_errs=2, cost=0.08), _fake_run(False, infra_error=True)],
            }
        }
        sc = bench_coding.summarize_coding_scorecard(trials_by_task)
        q_pike = sc["quadrants"]["pike_default"]
        self.assertEqual(q_pike["quality"]["passed"], 2)
        self.assertEqual(q_pike["quality"]["pass_rate"], 1.0)
        self.assertAlmostEqual(q_pike["economics"]["cost_per_solved_task_usd"], 0.05, places=6)
        self.assertEqual(q_pike["efficiency"]["edit_error_rate_pct"], 0.0)

        q_pi = sc["quadrants"]["pi_aligned"]
        self.assertEqual(q_pi["quality"]["infra_errors"], 1)
        self.assertEqual(q_pi["efficiency"]["edit_error_rate_pct"], 50.0)
        self.assertIsNone(q_pi["economics"]["cost_per_solved_task_usd"])

        paired = sc["paired_vs_pike_default"]["pi_aligned"]
        self.assertEqual(paired["total_pairs"], 2)
        self.assertEqual(paired["valid_pairs"], 1)
        self.assertEqual(paired["blocked_pairs"], 1)
        self.assertEqual(paired["pike_wins"], 1)
        self.assertTrue(paired["headline_withheld"])

    def test_compute_effective_cost_usd_resolves_gateway_prefixed_models(self):
        try:
            from bench import bench_tools, pike_protocol
        except ImportError:
            from scripts.bench import bench_tools, pike_protocol

        tokens = {"input": 100_000, "output": 10_000, "cache_read": 1_000_000, "cache_write": 0}
        canonical = pike_protocol.compute_effective_cost_usd(
            tokens, provider="kimi-coding", model="kimi-for-coding"
        )
        gateway = pike_protocol.compute_effective_cost_usd(
            tokens, provider="magpie", model="kimi-code-cn/kimi-for-coding"
        )
        self.assertIsNotNone(canonical)
        self.assertGreater(canonical, 0.0)
        self.assertEqual(gateway, canonical)

        for model_name in ("k3", "k3.1-pro"):
            direct = pike_protocol.compute_effective_cost_usd(tokens, provider="kimi-coding", model=model_name)
            routed = pike_protocol.compute_effective_cost_usd(
                tokens, provider="magpie", model=f"kimi-code-cn/{model_name}"
            )
            self.assertIsNotNone(direct)
            self.assertGreater(direct, 0.0)
            self.assertEqual(routed, direct)

        self.assertIsNone(
            pike_protocol.compute_effective_cost_usd(tokens, provider="magpie", model="unknown/nonexistent")
        )

        # Detailed JSONL parser also preserves in_session_cache_collapses for coding scorecard
        collapse_events = [
            (0.1, {"type": "event", "event": "patch", "patch": {"kind": "record_appended", "record": {"type": "assistant", "usage": {"input": 100, "output": 10, "cache_read": 900}}}}),
            (0.2, {"type": "event", "event": "patch", "patch": {"kind": "record_appended", "record": {"type": "assistant", "usage": {"input": 500, "output": 10, "cache_read": 0}}}}),
        ]
        detailed = bench_tools.parse_jsonl_events(collapse_events)
        self.assertEqual(detailed["tokens"]["in_session_cache_collapses"], 1)

    def test_k4_single_arm_trial_extracts_multiturn_telemetry(self):
        from unittest import mock

        try:
            from bench import bench_coding, bench_tools, pike_protocol
        except ImportError:
            from scripts.bench import bench_coding, bench_tools, pike_protocol

        arm = bench_coding.build_coding_arms(arm_filter="pike_default")[0]
        tok = {
            "input": 50_000,
            "output": 4_000,
            "cache_read": 200_000,
            "cache_write": 0,
            "cache_hit_pct": 80.0,
            "in_session_cache_collapses": 1,
        }
        fake_rpc_res = {
            "scenario": "k4_pike_default_t1",
            "profile": "pike",
            "rc": 0,
            "ready_ok": True,
            "timed_out": False,
            "wall_s": 18.45,
            "proc": {"self_cpu_ms": 120.5, "self_peak_pss_mb": 14.2, "self_peak_rss_mb": 18.0},
            "agent": {
                "turns": 7,
                "total_tool_calls": 11,
                "tool_calls_by_name": {"read": 4, "edit": 5, "bash": 2},
                "tool_errors": 2,
                "tool_errors_by_name": {"edit": 1, "bash": 1},
                "tool_records": [
                    {"name": "edit", "is_error": False},
                    {"name": "edit", "is_error": True},
                ],
                "ttft_ms": 310.0,
                "tokens": tok,
            },
            "turns": [{"user_turn": 1}, {"user_turn": 2}, {"user_turn": 3}],
        }

        prev_tmp = bench_coding.TMP_ROOT
        with tempfile.TemporaryDirectory(prefix="pike-k4-unit-", dir="/tmp") as td:
            bench_coding.TMP_ROOT = Path(td)
            try:
                with mock.patch.object(
                    bench_tools, "run_rpc_multi_turn_scenario", return_value=fake_rpc_res
                ) as mocked_rpc:
                    trial = bench_coding._run_single_arm_trial(
                        "K4",
                        arm,
                        0,
                        provider="magpie",
                        model="kimi-code-cn/kimi-for-coding",
                    )
                mocked_rpc.assert_called_once()
            finally:
                bench_coding.TMP_ROOT = prev_tmp

        expected_cost = pike_protocol.compute_effective_cost_usd(
            tok, provider="kimi-coding", model="kimi-for-coding"
        )
        self.assertFalse(trial["infra_error"])
        self.assertAlmostEqual(trial["wall_s"], 18.45, places=2)
        self.assertEqual(trial["agent"]["turns"], 7)
        self.assertEqual(trial["agent"]["total_tool_calls"], 11)
        self.assertEqual(trial["agent"]["edit_calls"], 5)
        self.assertEqual(trial["agent"]["edit_errors"], 1)
        self.assertEqual(trial["effective_cost_usd"], expected_cost)
        self.assertGreater(trial["effective_cost_usd"], 0.0)
        self.assertFalse(trial["accuracy"]["passed"])

    def test_render_coding_scorecard_html_and_cli_export(self):
        try:
            from bench import bench_coding
        except ImportError:
            from scripts.bench import bench_coding

        trials_by_task = {
            "K1": {
                "pike_default": [
                    {
                        "task_id": "K1",
                        "arm_id": "pike_default",
                        "trial": 1,
                        "rc": 0,
                        "infra_error": False,
                        "wall_s": 9.5,
                        "accuracy": {"passed": True, "score_pct": 100.0, "own_tests_rc": 0, "hidden_tests_rc": 0, "files_changed": 2, "lines_added": 12, "lines_deleted": 4},
                        "agent": {"turns": 3, "total_tool_calls": 6, "edit_calls": 2, "edit_errors": 0, "ttft_ms": 250.0, "tokens": {"cache_hit_pct": 88.5, "in_session_cache_collapses": 0}},
                        "proc": {"self_cpu_ms": 18.0, "self_peak_pss_mb": 11.4},
                        "effective_cost_usd": 0.0215,
                    }
                ],
                "pi_aligned": [
                    {
                        "task_id": "K1",
                        "arm_id": "pi_aligned",
                        "trial": 1,
                        "rc": 1,
                        "infra_error": True,
                        "wall_s": 14.2,
                        "accuracy": {"passed": False, "score_pct": 0.0, "own_tests_rc": 1, "hidden_tests_rc": 1, "files_changed": 1, "lines_added": 3, "lines_deleted": 2},
                        "agent": {"turns": 5, "total_tool_calls": 9, "edit_calls": 3, "edit_errors": 1, "ttft_ms": 410.0, "tokens": {"cache_hit_pct": 62.0, "in_session_cache_collapses": 1}},
                        "proc": {"self_cpu_ms": 95.0, "self_peak_pss_mb": 142.0},
                        "effective_cost_usd": 0.0480,
                    }
                ],
            },
            "K4": {
                "pike_default": [
                    {
                        "task_id": "K4",
                        "arm_id": "pike_default",
                        "trial": 1,
                        "rc": 0,
                        "infra_error": False,
                        "wall_s": 21.0,
                        "accuracy": {"passed": True, "score_pct": 100.0, "own_tests_rc": 0, "hidden_tests_rc": 0, "files_changed": 2, "lines_added": 28, "lines_deleted": 3},
                        "agent": {"turns": 6, "total_tool_calls": 10, "edit_calls": 3, "edit_errors": 0, "ttft_ms": 280.0, "tokens": {"cache_hit_pct": 91.0, "in_session_cache_collapses": 0}},
                        "proc": {"self_cpu_ms": 24.0, "self_peak_pss_mb": 12.1},
                        "effective_cost_usd": 0.0390,
                    }
                ],
                "pi_aligned": [
                    {
                        "task_id": "K4",
                        "arm_id": "pi_aligned",
                        "trial": 1,
                        "rc": 0,
                        "infra_error": False,
                        "wall_s": 31.4,
                        "accuracy": {"passed": False, "score_pct": 50.0, "own_tests_rc": 0, "hidden_tests_rc": 1, "files_changed": 2, "lines_added": 20, "lines_deleted": 5},
                        "agent": {"turns": 9, "total_tool_calls": 16, "edit_calls": 5, "edit_errors": 2, "ttft_ms": 520.0, "tokens": {"cache_hit_pct": 74.0, "in_session_cache_collapses": 0}},
                        "proc": {"self_cpu_ms": 110.0, "self_peak_pss_mb": 148.5},
                        "effective_cost_usd": 0.0710,
                    }
                ],
            },
        }
        summary = {
            "env": {
                "provider": "magpie",
                "model": "kimi-code-cn/kimi-for-coding<test>",
                "thinking": "high",
                "pike_protocol": "anthropic_messages",
                "pi_protocol": "anthropic_messages",
                "timestamp": "2026-12-16T14:00:00+0900",
            },
            "tasks": ["K1", "K4"],
            "trials": 1,
            "arms": [
                {"arm_id": "pike_default", "profile": "pike", "label": "Pike default (6 tools)"},
                {"arm_id": "pi_aligned", "profile": "pi_clean", "label": "Pi aligned (6 tools: +grep,+find)"},
            ],
            "scorecard": bench_coding.summarize_coding_scorecard(
                trials_by_task, provider="magpie", model="kimi-code-cn/kimi-for-coding"
            ),
            "results": trials_by_task,
        }

        html_doc = bench_coding.render_coding_scorecard_html(summary)
        self.assertTrue(html_doc.startswith("<!DOCTYPE html>"))
        self.assertIn("</html>", html_doc)
        self.assertNotIn("<script", html_doc.lower())
        self.assertNotIn("http://", html_doc)
        self.assertNotIn("https://", html_doc)
        self.assertIn("&lt;test&gt;", html_doc)

        for heading in ("Quality", "Efficiency", "Economics", "Runtime", "Per-Task Results", "Paired Outcomes"):
            self.assertIn(heading, html_doc)
        for token in (
            "Pike default (6 tools)",
            "Pi aligned (6 tools: +grep,+find)",
            "pike_default",
            "pi_aligned",
            "K1 · bugfix_cache_ttl",
            "K4 · multiturn_dev_host",
            "INFRA ERR",
            "PASS",
            "FAIL",
            "HEADLINE WITHHELD",
        ):
            self.assertIn(token, html_doc)

        with tempfile.TemporaryDirectory(prefix="pike-coding-html-") as td:
            summary_path = Path(td) / "summary.json"
            html_path = Path(td) / "scorecard.html"
            summary_path.write_text(json.dumps(summary), encoding="utf-8")
            rc = bench_coding.main(["--summary-json", str(summary_path), "--export-html", str(html_path)])
            self.assertEqual(rc, 0)
            self.assertTrue(html_path.is_file())
            self.assertEqual(html_path.read_text(encoding="utf-8"), html_doc)

    def test_pricing_static_codex_and_gateway_models_probe(self):
        import http.server
        import threading

        try:
            from bench import common as bench_common, pike_protocol
        except ImportError:
            from scripts.bench import common as bench_common, pike_protocol

        pike_protocol._clear_gateway_models_cache()
        tokens = {
            "input": 1_000_000,
            "output": 1_000_000,
            "cache_read": 1_000_000,
            "cache_write": 1_000_000,
        }
        # Static table lookup for codex/gpt-6-luna and OpenAI GPT-5 entries
        luna_cost = pike_protocol.compute_effective_cost_usd(
            tokens, provider="magpie", model="codex/gpt-6-luna"
        )
        self.assertAlmostEqual(luna_cost, 0.10 + 0.50 + 0.01 + 0.125, places=6)
        gpt5_cost = pike_protocol.compute_effective_cost_usd(
            tokens, provider="openai", model="gpt-5-codex"
        )
        self.assertAlmostEqual(gpt5_cost, 1.25 + 10.0 + 0.125 + 0.0, places=6)

        # Mock local /v1/models gateway returning per-token USD strings & native_endpoints
        hits = {"count": 0}
        models_payload = {
            "object": "list",
            "data": [
                {
                    "id": "custom/live-per-token",
                    "native_endpoints": ["/v1/responses"],
                    "pricing": {
                        "prompt": "0.0000002",
                        "completion": "0.0000008",
                        "input_cache_read": "0.00000002",
                        "input_cache_write": "0.00000025",
                    },
                },
                {
                    "id": "custom/dual-endpoint",
                    "native_endpoints": ["/v1/responses", "/v1/chat/completions"],
                    "pricing": {
                        "prompt": "2.0",
                        "completion": "8.0",
                        "input_cache_read": "0.2",
                        "input_cache_write": "0.0",
                    },
                },
            ],
        }

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                hits["count"] += 1
                body = json.dumps(models_payload).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, format: str, *args) -> None:
                return

        server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        port = server.server_address[1]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            base_url = f"http://127.0.0.1:{port}/v1"
            live_cost = pike_protocol.compute_effective_cost_usd(
                tokens, provider="magpie", model="custom/live-per-token", base_url=base_url
            )
            # 0.20 + 0.80 + 0.02 + 0.25 = 1.27
            self.assertAlmostEqual(live_cost, 1.27, places=6)
            # Already per-1M pricing (>= 0.01) is not scaled by 1e6
            dual_cost = pike_protocol.compute_effective_cost_usd(
                tokens, provider="magpie", model="custom/dual-endpoint", base_url=base_url
            )
            self.assertAlmostEqual(dual_cost, 10.2, places=6)

            # Protocol auto-alignment via /v1/models native_endpoints
            self.assertEqual(
                bench_common.infer_default_protocol(
                    "magpie", "custom/live-per-token", base_url=base_url
                ),
                "openai_responses",
            )
            self.assertIsNone(
                bench_common.infer_default_protocol(
                    "magpie", "custom/dual-endpoint", base_url=base_url
                )
            )
            # Explicit override always wins
            self.assertEqual(
                pike_protocol.infer_default_protocol(
                    "magpie",
                    "custom/live-per-token",
                    explicit_protocol="openai_chat_completions",
                    base_url=base_url,
                ),
                "openai_chat_completions",
            )
            # Process cache ensures /v1/models was only probed once for this URL
            self.assertEqual(hits["count"], 1)
        finally:
            server.shutdown()
            server.server_close()

        # Heuristic fallback when offline/unreachable
        self.assertEqual(
            pike_protocol.infer_default_protocol(
                "magpie", "codex/gpt-6-luna", base_url="http://127.0.0.1:1/v1"
            ),
            "openai_responses",
        )
        self.assertIsNone(
            pike_protocol.infer_default_protocol(
                "kimi-coding", "kimi-for-coding", base_url="http://127.0.0.1:1/v1"
            )
        )

    def test_k5_to_k8_fixtures_fail_initially_and_pass_with_reference_solutions(self):
        import subprocess
        import sys
        import time

        try:
            from bench import bench_coding
        except ImportError:
            from scripts.bench import bench_coding

        # Structural guarantees on K5-K8
        self.assertGreaterEqual(len(bench_coding.K5_FILES), 20)
        self.assertGreaterEqual(len(bench_coding.K6_FILES["chronokit/engine.py"].splitlines()), 2400)
        self.assertEqual(len(bench_coding.K7_FILES), 12)
        self.assertEqual(len(bench_coding.K7_PROMPTS), 5)
        self.assertEqual(len(bench_coding.K8_FILES), 7)

        def _apply_k5_solution(repo: Path) -> None:
            (repo / "flowkit" / "core" / "types.py").write_text(
                "from dataclasses import dataclass\n"
                "from enum import Enum\n\n\n"
                "class StepStatus(str, Enum):\n"
                '    OK = "ok"\n'
                '    FAILED = "failed"\n'
                '    DUPLICATE = "duplicate"\n\n\n'
                "@dataclass(frozen=True)\n"
                "class Envelope:\n"
                "    event_id: str\n"
                "    idempotency_key: str\n"
                "    created_ms: int\n"
                "    currency: str\n"
                "    amount_cents: int\n"
                "    account: str\n"
                "    sku: str\n"
                "    quantity: int = 1\n\n"
                "    def __post_init__(self) -> None:\n"
                "        for name, val in (('created_ms', self.created_ms), ('amount_cents', self.amount_cents), ('quantity', self.quantity)):\n"
                "            if isinstance(val, bool) or not isinstance(val, int):\n"
                "                raise TypeError(f'{name} must be int')\n"
                "        if not self.event_id or not self.idempotency_key:\n"
                "            raise ValueError('event_id and idempotency_key must be non-empty')\n"
                "        if len(self.currency) != 3 or not (self.currency.isascii() and self.currency.isalpha() and self.currency.isupper()):\n"
                "            raise ValueError('currency must be 3 uppercase ASCII letters')\n\n\n"
                "@dataclass(frozen=True)\n"
                "class StepResult:\n"
                "    status: StepStatus\n"
                "    envelope: Envelope\n"
                "    error_code: str | None = None\n"
                '    detail: str = ""\n\n\n'
                "@dataclass(frozen=True)\n"
                "class BatchResult:\n"
                "    committed: bool\n"
                "    results: tuple[StepResult, ...]\n"
                "    error_code: str | None = None\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "core" / "__init__.py").write_text(
                "from .errors import *\n"
                "from .ledger import StateStore\n"
                "from .types import BatchResult, Envelope, StepResult, StepStatus\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "__init__.py").write_text(
                "from .core.errors import (\n"
                "    ERR_ACCOUNT_FROZEN, ERR_DUPLICATE_KEY, ERR_INSUFFICIENT_STOCK,\n"
                "    ERR_INVALID_CURRENCY, ERR_LIMIT_EXCEEDED, ERR_NEGATIVE_AMOUNT, ERR_SETTLEMENT_REJECTED,\n"
                ")\n"
                "from .core.ledger import StateStore\n"
                "from .core.types import BatchResult, Envelope, StepResult, StepStatus\n"
                "from .pipeline.builder import build_default_pipeline\n"
                "from .pipeline.runner import PipelineRunner\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "core" / "ledger.py").write_text(
                "from dataclasses import dataclass, field\n"
                "from typing import Any\n\n\n"
                "@dataclass\n"
                "class StateStore:\n"
                "    balances: dict[str, int] = field(default_factory=dict)\n"
                "    inventory: dict[str, int] = field(default_factory=dict)\n"
                "    processed_keys: set[str] = field(default_factory=set)\n"
                "    audit_log: list[str] = field(default_factory=list)\n\n"
                "    def snapshot(self) -> dict[str, Any]:\n"
                "        return {\n"
                '            "balances": dict(self.balances),\n'
                '            "inventory": dict(self.inventory),\n'
                '            "processed_keys": set(self.processed_keys),\n'
                '            "audit_log": list(self.audit_log),\n'
                "        }\n\n"
                "    def restore(self, snap: dict[str, Any]) -> None:\n"
                '        self.balances = dict(snap["balances"])\n'
                '        self.inventory = dict(snap["inventory"])\n'
                '        self.processed_keys = set(snap["processed_keys"])\n'
                '        self.audit_log = list(snap["audit_log"])\n',
                encoding="utf-8",
            )
            (repo / "flowkit" / "adapters" / "http_adapter.py").write_text(
                "from typing import Any\n"
                "from ..core.types import Envelope\n\n"
                "def parse_http_order(raw: dict[str, Any]) -> Envelope:\n"
                "    return Envelope(\n"
                '        event_id=str(raw["id"]),\n'
                '        idempotency_key=str(raw.get("idempotency_key") or raw["id"]),\n'
                '        created_ms=int(round(float(raw["timestamp"]) * 1000)),\n'
                '        currency=str(raw["currency"]).upper(),\n'
                '        amount_cents=int(round(float(raw["amount"]) * 100)),\n'
                '        account=str(raw["account"]),\n'
                '        sku=str(raw["sku"]),\n'
                '        quantity=int(raw.get("quantity", 1)),\n'
                "    )\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "adapters" / "queue_adapter.py").write_text(
                "from typing import Any\n"
                "from ..core.types import Envelope\n\n"
                "def parse_queue_message(raw: dict[str, Any]) -> Envelope:\n"
                "    return Envelope(\n"
                '        event_id=str(raw["msg_id"]),\n'
                '        idempotency_key=str(raw["idem_key"]),\n'
                '        created_ms=int(round(float(raw["ts"]) * 1000)),\n'
                '        currency=str(raw["ccy"]).upper(),\n'
                '        amount_cents=int(round(float(raw["amt"]) * 100)),\n'
                '        account=str(raw["acct"]),\n'
                '        sku=str(raw["item"]),\n'
                '        quantity=int(raw.get("qty", 1)),\n'
                "    )\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "adapters" / "webhook_adapter.py").write_text(
                "from typing import Any\n"
                "from ..core.types import Envelope\n\n"
                "def parse_webhook_event(raw: dict[str, Any]) -> Envelope:\n"
                '    data = raw.get("data") or {}\n'
                "    return Envelope(\n"
                '        event_id=str(raw["event_id"]),\n'
                '        idempotency_key=str(raw.get("delivery_id") or raw["event_id"]),\n'
                '        created_ms=int(round(float(raw["sent_at"]) * 1000)),\n'
                '        currency=str(data["currency"]).upper(),\n'
                '        amount_cents=int(round(float(data["amount"]) * 100)),\n'
                '        account=str(data["account"]),\n'
                '        sku=str(data["sku"]),\n'
                '        quantity=int(data.get("quantity", 1)),\n'
                "    )\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "adapters" / "export_adapter.py").write_text(
                "from typing import Any\n"
                "from ..core.types import StepResult\n\n"
                "def format_result(result: StepResult) -> dict[str, Any]:\n"
                "    return {\n"
                '        "status": result.status.value,\n'
                '        "event_id": result.envelope.event_id,\n'
                '        "idempotency_key": result.envelope.idempotency_key,\n'
                '        "error_code": result.error_code,\n'
                '        "currency": result.envelope.currency,\n'
                '        "amount_cents": result.envelope.amount_cents,\n'
                "    }\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "currency_policy.py").write_text(
                "from ..core.errors import ERR_INVALID_CURRENCY\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def check_currency(env: Envelope, allowed: set[str]) -> StepResult:\n"
                "    if env.currency not in allowed:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_INVALID_CURRENCY)\n"
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "amount_policy.py").write_text(
                "from ..core.errors import ERR_LIMIT_EXCEEDED, ERR_NEGATIVE_AMOUNT\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def check_amount(env: Envelope, max_cents: int) -> StepResult:\n"
                "    if env.amount_cents <= 0:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_NEGATIVE_AMOUNT)\n"
                "    if env.amount_cents > max_cents:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_LIMIT_EXCEEDED)\n"
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "idempotency_policy.py").write_text(
                "from ..core.errors import ERR_DUPLICATE_KEY\n"
                "from ..core.ledger import StateStore\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def check_idempotency(env: Envelope, store: StateStore) -> StepResult:\n"
                "    if env.idempotency_key in store.processed_keys:\n"
                "        return StepResult(StepStatus.DUPLICATE, env, ERR_DUPLICATE_KEY)\n"
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "account_policy.py").write_text(
                "from ..core.errors import ERR_ACCOUNT_FROZEN\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def check_account(env: Envelope, frozen_accounts: set[str]) -> StepResult:\n"
                "    if env.account in frozen_accounts:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_ACCOUNT_FROZEN)\n"
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "inventory_policy.py").write_text(
                "from ..core.errors import ERR_INSUFFICIENT_STOCK\n"
                "from ..core.ledger import StateStore\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def reserve_inventory(env: Envelope, store: StateStore) -> StepResult:\n"
                "    if env.quantity <= 0 or store.inventory.get(env.sku, 0) < env.quantity:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_INSUFFICIENT_STOCK)\n"
                "    store.inventory[env.sku] = store.inventory.get(env.sku, 0) - env.quantity\n"
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "policies" / "settlement_policy.py").write_text(
                "from ..core.errors import ERR_SETTLEMENT_REJECTED\n"
                "from ..core.ledger import StateStore\n"
                "from ..core.types import Envelope, StepResult, StepStatus\n\n"
                "def apply_settlement(env: Envelope, store: StateStore) -> StepResult:\n"
                "    if store.balances.get(env.account, 0) < env.amount_cents:\n"
                "        return StepResult(StepStatus.FAILED, env, ERR_SETTLEMENT_REJECTED)\n"
                "    store.balances[env.account] = store.balances.get(env.account, 0) - env.amount_cents\n"
                "    store.processed_keys.add(env.idempotency_key)\n"
                '    store.audit_log.append(f"settled:{env.event_id}:{env.amount_cents}")\n'
                "    return StepResult(StepStatus.OK, env)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "pipeline" / "step.py").write_text(
                "from typing import Callable\n"
                "from ..core.ledger import StateStore\n"
                "from ..core.types import Envelope, StepResult\n\n"
                "StepFn = Callable[[Envelope, StateStore], StepResult]\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "pipeline" / "runner.py").write_text(
                "from ..core.ledger import StateStore\n"
                "from ..core.types import BatchResult, Envelope, StepResult, StepStatus\n"
                "from .step import StepFn\n\n\n"
                "class PipelineRunner:\n"
                "    def __init__(self, steps: list[StepFn]) -> None:\n"
                "        self.steps = list(steps)\n\n"
                "    def run_one(self, env: Envelope, store: StateStore) -> StepResult:\n"
                "        snap = store.snapshot()\n"
                "        last = StepResult(StepStatus.OK, env)\n"
                "        for step in self.steps:\n"
                "            last = step(env, store)\n"
                "            if last.status != StepStatus.OK:\n"
                "                if last.status == StepStatus.FAILED:\n"
                "                    store.restore(snap)\n"
                "                return last\n"
                "        return last\n\n"
                "    def run_batch(self, envelopes: list[Envelope], store: StateStore) -> BatchResult:\n"
                "        snap = store.snapshot()\n"
                "        results: list[StepResult] = []\n"
                "        for env in envelopes:\n"
                "            res = self.run_one(env, store)\n"
                "            results.append(res)\n"
                "            if res.status == StepStatus.FAILED:\n"
                "                store.restore(snap)\n"
                "                return BatchResult(committed=False, results=tuple(results), error_code=res.error_code)\n"
                "        return BatchResult(committed=True, results=tuple(results), error_code=None)\n",
                encoding="utf-8",
            )
            (repo / "flowkit" / "pipeline" / "builder.py").write_text(
                "from ..policies.account_policy import check_account\n"
                "from ..policies.amount_policy import check_amount\n"
                "from ..policies.currency_policy import check_currency\n"
                "from ..policies.idempotency_policy import check_idempotency\n"
                "from ..policies.inventory_policy import reserve_inventory\n"
                "from ..policies.settlement_policy import apply_settlement\n"
                "from .runner import PipelineRunner\n\n"
                "def build_default_pipeline(*, allowed_currencies: set[str] | None = None, max_cents: int = 1_000_000, frozen_accounts: set[str] | None = None) -> PipelineRunner:\n"
                '    allowed = allowed_currencies or {"USD", "EUR"}\n'
                "    frozen = frozen_accounts or set()\n"
                "    return PipelineRunner([\n"
                "        lambda ev, _s: check_currency(ev, allowed),\n"
                "        lambda ev, _s: check_amount(ev, max_cents),\n"
                "        lambda ev, _s: check_account(ev, frozen),\n"
                "        lambda ev, st: check_idempotency(ev, st),\n"
                "        lambda ev, st: reserve_inventory(ev, st),\n"
                "        lambda ev, st: apply_settlement(ev, st),\n"
                "    ])\n",
                encoding="utf-8",
            )
            (repo / "tests" / "test_flowkit.py").write_text(
                "import unittest\n"
                "from flowkit import StateStore, StepStatus, build_default_pipeline\n"
                "from flowkit.adapters import format_result, parse_http_order\n\n"
                "class TestFlowkitBasic(unittest.TestCase):\n"
                "    def test_single_http_order(self) -> None:\n"
                '        store = StateStore(balances={"alice": 5000}, inventory={"sku1": 3})\n'
                "        runner = build_default_pipeline()\n"
                '        ev = parse_http_order({"id": "e1", "idempotency_key": "k1", "timestamp": 1700000000.5, "currency": "USD", "amount": 12.50, "account": "alice", "sku": "sku1", "quantity": 1})\n'
                "        res = runner.run_one(ev, store)\n"
                "        self.assertEqual(res.status, StepStatus.OK)\n"
                '        self.assertEqual(format_result(res)["event_id"], "e1")\n',
                encoding="utf-8",
            )

        def _apply_k6_solution(repo: Path) -> None:
            p = repo / "chronokit" / "engine.py"
            src = p.read_text(encoding="utf-8")
            src = src.replace(
                "for v in range(start, end, step):",
                "for v in range(start, end + 1, step):",
                1,
            )
            src = src.replace(
                "    total = 0\n"
                "    for w_start, w_end in windows:\n"
                "        lo = max(start_min, w_start)\n"
                "        hi = min(end_min, w_end)\n"
                "        if hi > lo:\n"
                "            total += hi - lo\n"
                "    return total",
                "    clipped = []\n"
                "    for w_start, w_end in windows:\n"
                "        lo = max(start_min, w_start)\n"
                "        hi = min(end_min, w_end)\n"
                "        if hi > lo:\n"
                "            clipped.append((lo, hi))\n"
                "    if not clipped:\n"
                "        return 0\n"
                "    clipped.sort()\n"
                "    merged_lo, merged_hi = clipped[0]\n"
                "    total = 0\n"
                "    for lo, hi in clipped[1:]:\n"
                "        if lo <= merged_hi:\n"
                "            merged_hi = max(merged_hi, hi)\n"
                "        else:\n"
                "            total += merged_hi - merged_lo\n"
                "            merged_lo, merged_hi = lo, hi\n"
                "    total += merged_hi - merged_lo\n"
                "    return total",
                1,
            )
            src = src.replace(
                "matched.sort(key=lambda r: (r.priority, r.specificity, r.rule_id))",
                "matched.sort(key=lambda r: (r.priority, -r.specificity, r.rule_id))",
                1,
            )
            src = src.replace(
                "        if hour >= 24:\n"
                "            hour = 0\n"
                "            return TimePoint(day, sorted_hours[0], sorted_mins[0]).to_total_minutes()",
                "        if hour >= 24:\n"
                "            day += 1\n"
                "            hour = 0\n"
                "            return TimePoint(day, sorted_hours[0], sorted_mins[0]).to_total_minutes()",
                1,
            )
            p.write_text(src, encoding="utf-8")

        def _apply_k7_solution(repo: Path) -> None:
            (repo / "storekit" / "wal.py").write_text(
                "from pathlib import Path\n"
                "from typing import Any\n"
                "from .codec import decode_record_at, encode_record\n"
                "from .errors import CorruptRecordError\n\n\n"
                "class WriteAheadLog:\n"
                "    def __init__(self, path: Path) -> None:\n"
                "        self.path = path\n"
                "        self.path.parent.mkdir(parents=True, exist_ok=True)\n"
                "        if not self.path.exists():\n"
                '            self.path.write_bytes(b"")\n\n'
                "    def append(self, record: dict[str, Any]) -> None:\n"
                '        with open(self.path, "ab") as f:\n'
                "            f.write(encode_record(record))\n"
                "            f.flush()\n\n"
                "    def replay(self) -> list[dict[str, Any]]:\n"
                "        buf = self.path.read_bytes()\n"
                "        records: list[dict[str, Any]] = []\n"
                "        offset = 0\n"
                "        while offset < len(buf):\n"
                "            try:\n"
                "                rec, next_off = decode_record_at(buf, offset)\n"
                "            except CorruptRecordError:\n"
                '                with open(self.path, "r+b") as f:\n'
                "                    f.truncate(offset)\n"
                "                break\n"
                "            records.append(rec)\n"
                "            offset = next_off\n"
                "        return records\n\n"
                "    def reset(self) -> None:\n"
                '        self.path.write_bytes(b"")\n',
                encoding="utf-8",
            )
            (repo / "storekit" / "manifest.py").write_text(
                "import json\n"
                "import os\n"
                "from dataclasses import dataclass, field\n"
                "from pathlib import Path\n\n\n"
                "@dataclass\n"
                "class Manifest:\n"
                "    segments: list[str] = field(default_factory=list)\n"
                "    next_seg_id: int = 1\n"
                "    last_seq: int = 0\n\n"
                "    @classmethod\n"
                "    def load(cls, path: Path) -> 'Manifest':\n"
                "        if not path.is_file():\n"
                "            return cls()\n"
                '        data = json.loads(path.read_text(encoding="utf-8"))\n'
                '        return cls(segments=list(data.get("segments") or []), next_seg_id=int(data.get("next_seg_id", 1)), last_seq=int(data.get("last_seq", 0)))\n\n'
                "    def save(self, path: Path) -> None:\n"
                '        payload = {"segments": self.segments, "next_seg_id": self.next_seg_id, "last_seq": self.last_seq}\n'
                '        tmp_path = Path(f"{path}.tmp")\n'
                '        with open(tmp_path, "w", encoding="utf-8") as f:\n'
                '            f.write(json.dumps(payload, indent=2) + "\\n")\n'
                "            f.flush()\n"
                "            os.fsync(f.fileno())\n"
                "        os.replace(tmp_path, path)\n",
                encoding="utf-8",
            )
            (repo / "storekit" / "compactor.py").write_text(
                "from pathlib import Path\n"
                "from .memtable import VersionedEntry\n"
                "from .segment import SegmentReader, SegmentWriter\n\n\n"
                "def compact_segments(\n"
                "    data_dir: Path,\n"
                "    seg_names: list[str],\n"
                "    out_path: Path,\n"
                "    *,\n"
                "    active_snapshot_seqs: list[int] | None = None,\n"
                ") -> list[VersionedEntry]:\n"
                "    by_key: dict[str, list[VersionedEntry]] = {}\n"
                "    for name in seg_names:\n"
                "        for entry in SegmentReader(data_dir / name).read_all():\n"
                "            by_key.setdefault(entry.key, []).append(entry)\n"
                "    snap_seqs = sorted(active_snapshot_seqs or [])\n"
                "    min_snap = snap_seqs[0] if snap_seqs else None\n"
                "    kept: list[VersionedEntry] = []\n"
                "    for key in sorted(by_key):\n"
                "        versions = sorted(by_key[key], key=lambda e: e.seq)\n"
                "        if min_snap is None:\n"
                "            latest = versions[-1]\n"
                "            if latest.value is not None:\n"
                "                kept.append(latest)\n"
                "            continue\n"
                "        keep_seqs: set[int] = set()\n"
                "        for s in snap_seqs:\n"
                "            vis = [v for v in versions if v.seq <= s]\n"
                "            if vis:\n"
                "                keep_seqs.add(vis[-1].seq)\n"
                "        latest = versions[-1]\n"
                "        if latest.value is not None or latest.seq > min_snap:\n"
                "            keep_seqs.add(latest.seq)\n"
                "        for v in versions:\n"
                "            if v.seq in keep_seqs:\n"
                "                kept.append(v)\n"
                "    SegmentWriter.write(out_path, kept)\n"
                "    return kept\n",
                encoding="utf-8",
            )
            (repo / "storekit" / "store.py").write_text(
                "from pathlib import Path\n"
                "from .compactor import compact_segments\n"
                "from .manifest import Manifest\n"
                "from .memtable import MemTable, VersionedEntry\n"
                "from .segment import SegmentReader, SegmentWriter\n"
                "from .snapshot import Snapshot, SnapshotManager\n"
                "from .wal import WriteAheadLog\n\n\n"
                "class KVStore:\n"
                "    def __init__(self, data_dir: str | Path) -> None:\n"
                "        self.data_dir = Path(data_dir)\n"
                "        self.data_dir.mkdir(parents=True, exist_ok=True)\n"
                '        self.manifest_path = self.data_dir / "manifest.json"\n'
                '        tmp_manifest = Path(f"{self.manifest_path}.tmp")\n'
                "        if tmp_manifest.exists():\n"
                "            tmp_manifest.unlink()\n"
                '        self.wal = WriteAheadLog(self.data_dir / "wal.log")\n'
                "        self.manifest = Manifest.load(self.manifest_path)\n"
                "        self.mem = MemTable()\n"
                "        self.snapshots = SnapshotManager()\n"
                "        self.seq = self.manifest.last_seq\n"
                "        self._gc_segments()\n"
                "        self._recover()\n\n"
                "    def _recover(self) -> None:\n"
                "        for rec in self.wal.replay():\n"
                '            op = rec.get("op")\n'
                '            key = str(rec["key"])\n'
                '            seq = int(rec.get("seq", self.seq + 1))\n'
                "            if seq > self.seq:\n"
                "                self.seq = seq\n"
                '            if op == "put":\n'
                '                self.mem.put(key, str(rec["value"]), seq)\n'
                '            elif op == "delete":\n'
                "                self.mem.delete(key, seq)\n\n"
                "    def _gc_segments(self) -> None:\n"
                "        live = set(self.manifest.segments) | self.snapshots.pinned_segment_names()\n"
                '        for p in self.data_dir.glob("*.seg"):\n'
                "            if p.name not in live:\n"
                "                p.unlink(missing_ok=True)\n\n"
                "    def put(self, key: str, value: str) -> int:\n"
                "        self.seq += 1\n"
                '        self.wal.append({"op": "put", "key": key, "value": value, "seq": self.seq})\n'
                "        self.mem.put(key, value, self.seq)\n"
                "        return self.seq\n\n"
                "    def delete(self, key: str) -> int:\n"
                "        self.seq += 1\n"
                '        self.wal.append({"op": "delete", "key": key, "seq": self.seq})\n'
                "        self.mem.delete(key, self.seq)\n"
                "        return self.seq\n\n"
                "    def create_snapshot(self) -> Snapshot:\n"
                "        return self.snapshots.create(self.seq, tuple(self.manifest.segments))\n\n"
                "    def release_snapshot(self, snap: Snapshot) -> None:\n"
                "        self.snapshots.release(snap)\n"
                "        self._gc_segments()\n\n"
                "    def _all_entries(self) -> list[VersionedEntry]:\n"
                "        entries: list[VersionedEntry] = []\n"
                "        for seg_name in self.manifest.segments:\n"
                "            entries.extend(SegmentReader(self.data_dir / seg_name).read_all())\n"
                "        entries.extend(self.mem.all_entries())\n"
                "        return entries\n\n"
                "    def read_at(self, key: str, seq: int) -> str | None:\n"
                "        best: VersionedEntry | None = None\n"
                "        for entry in self._all_entries():\n"
                "            if entry.key == key and entry.seq <= seq and (best is None or entry.seq >= best.seq):\n"
                "                best = entry\n"
                "        return best.value if best is not None else None\n\n"
                "    def get(self, key: str) -> str | None:\n"
                "        return self.read_at(key, self.seq)\n\n"
                "    def scan_prefix(self, prefix: str, *, seq: int | None = None, limit: int | None = None) -> list[tuple[str, str]]:\n"
                "        eff_seq = self.seq if seq is None else seq\n"
                "        best_by_key: dict[str, VersionedEntry] = {}\n"
                "        for entry in self._all_entries():\n"
                "            if entry.seq <= eff_seq and entry.key.startswith(prefix):\n"
                "                prev = best_by_key.get(entry.key)\n"
                "                if prev is None or entry.seq >= prev.seq:\n"
                "                    best_by_key[entry.key] = entry\n"
                "        out = [(k, best_by_key[k].value) for k in sorted(best_by_key) if best_by_key[k].value is not None]\n"
                "        return out[:limit] if limit is not None else out\n\n"
                "    def flush(self) -> str | None:\n"
                "        entries = self.mem.all_entries()\n"
                "        if not entries:\n"
                "            return None\n"
                '        seg_name = f"seg_{self.manifest.next_seg_id:06d}.seg"\n'
                "        self.manifest.next_seg_id += 1\n"
                "        SegmentWriter.write(self.data_dir / seg_name, entries)\n"
                "        self.manifest.segments.append(seg_name)\n"
                "        self.manifest.last_seq = self.seq\n"
                "        self.manifest.save(self.manifest_path)\n"
                "        self.mem.clear()\n"
                "        self.wal.reset()\n"
                "        return seg_name\n\n"
                "    def compact(self) -> str | None:\n"
                "        self.flush()\n"
                "        if not self.manifest.segments:\n"
                "            return None\n"
                '        out_name = f"seg_{self.manifest.next_seg_id:06d}.seg"\n'
                "        self.manifest.next_seg_id += 1\n"
                "        snap_seqs = [s.seq for s in self.snapshots.active_snapshots()]\n"
                "        compact_segments(self.data_dir, self.manifest.segments, self.data_dir / out_name, active_snapshot_seqs=snap_seqs)\n"
                "        self.manifest.segments = [out_name]\n"
                "        self.manifest.last_seq = self.seq\n"
                "        self.manifest.save(self.manifest_path)\n"
                "        self._gc_segments()\n"
                "        return out_name\n",
                encoding="utf-8",
            )

        def _apply_k8_solution(repo: Path) -> None:
            cancel_p = repo / "dagrunner" / "cancellation.py"
            cancel_src = cancel_p.read_text(encoding="utf-8")
            cancel_src = cancel_src.replace(
                "        with self._lock:\n"
                "            if self._cancelled:\n"
                "                return\n"
                "            self._cancelled = True\n"
                "            cbs = list(self._callbacks)\n"
                "            for cb in cbs:\n"
                "                cb()",
                "        with self._lock:\n"
                "            if self._cancelled:\n"
                "                return\n"
                "            self._cancelled = True\n"
                "            cbs = list(self._callbacks)\n"
                "        for cb in cbs:\n"
                "            cb()",
                1,
            )
            cancel_p.write_text(cancel_src, encoding="utf-8")

            sched_p = repo / "dagrunner" / "scheduler.py"
            sched_src = sched_p.read_text(encoding="utf-8")
            sched_src = sched_src.replace(
                "    def cancel(self) -> None:\n"
                "        with self._lock:\n"
                "            self._token.cancel()",
                "    def cancel(self) -> None:\n"
                "        self._token.cancel()",
                1,
            )
            sched_src = sched_src.replace(
                "        self._latch.mark_finished(node_id, notify=True)\n"
                "        if self._on_complete is not None:\n"
                "            self._on_complete(node_id, NodeState.DONE)",
                "        self._latch.mark_finished(node_id, notify=True)",
                1,
            )
            sched_src = sched_src.replace(
                "        with self._lock:\n"
                "            self._results[node_id] = val\n"
                "            self._mark_done_locked(node_id)\n"
                "        self._check_and_submit_dependents(node_id)",
                "        with self._lock:\n"
                "            self._results[node_id] = val\n"
                "            self._mark_done_locked(node_id)\n"
                "        if self._on_complete is not None:\n"
                "            self._on_complete(node_id, NodeState.DONE)\n"
                "        self._check_and_submit_dependents(node_id)",
                1,
            )
            sched_src = sched_src.replace(
                "self._latch.mark_finished(node_id, notify=False)",
                "self._latch.mark_finished(node_id, notify=True)",
                1,
            )
            sched_src = sched_src.replace(
                "self._latch.mark_finished(child, notify=False)",
                "self._latch.mark_finished(child, notify=True)",
                1,
            )
            sched_src = sched_src.replace(
                "        for child in self._dependents[completed_id]:\n"
                "            with self._lock:\n"
                "                ready = (\n"
                "                    self._states[child] == NodeState.PENDING\n"
                "                    and all(self._states[d] == NodeState.DONE for d in self._nodes[child].deps)\n"
                "                )\n"
                "            if ready:\n"
                "                with self._lock:\n"
                "                    self._mark_ready_locked(child)\n"
                "                to_submit.append(child)",
                "        with self._lock:\n"
                "            for child in self._dependents[completed_id]:\n"
                "                if (\n"
                "                    self._states[child] == NodeState.PENDING\n"
                "                    and all(self._states[d] == NodeState.DONE for d in self._nodes[child].deps)\n"
                "                ):\n"
                "                    self._mark_ready_locked(child)\n"
                "                    to_submit.append(child)",
                1,
            )
            sched_p.write_text(sched_src, encoding="utf-8")

        solvers = {
            "K5": _apply_k5_solution,
            "K6": _apply_k6_solution,
            "K7": _apply_k7_solution,
            "K8": _apply_k8_solution,
        }

        from concurrent.futures import ThreadPoolExecutor

        def _verify_k5_k8(item):
            tid, apply_fn = item
            repo_dir = bench_coding.materialize_coding_fixture(tid, Path(td) / tid)

            # Verify K6 own test output exceeds 120 KiB with >= 60 KiB after the last failure
            if tid == "K6":
                noisy = subprocess.run(
                    [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-v"],
                    cwd=repo_dir,
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                combined = noisy.stdout + noisy.stderr
                total_bytes = len(combined.encode("utf-8"))
                last_fail = max(combined.rfind("FAIL"), combined.rfind("AssertionError"))
                after_last_bytes = len(combined[last_fail:].encode("utf-8")) if last_fail >= 0 else 0
                self.assertGreaterEqual(total_bytes, 120_000, f"K6 noisy test output too small: {total_bytes} bytes")
                self.assertGreaterEqual(after_last_bytes, 60_000, f"K6 trailing bytes after failure too small: {after_last_bytes}")
                self.assertNotEqual(noisy.returncode, 0)

            # 1. Unfixed fixture must fail hidden tests cleanly and quickly
            t0 = time.monotonic()
            before = bench_coding.grade_coding_workspace(tid, repo_dir)
            elapsed_before = time.monotonic() - t0
            self.assertFalse(before["passed"], f"{tid} unfixed fixture unexpectedly passed")
            self.assertNotEqual(before["hidden_tests_rc"], 0, f"{tid} hidden tests should fail initially")
            if tid == "K6":
                self.assertNotEqual(before["own_tests_rc"], 0)
            else:
                self.assertEqual(before["own_tests_rc"], 0, f"{tid} baseline own tests should pass initially")
            self.assertLess(elapsed_before, 5.0, f"{tid} initial grading too slow ({elapsed_before:.2f}s)")

            # 2. Applying reference solution must pass both own and hidden tests in <3s
            apply_fn(repo_dir)
            t1 = time.monotonic()
            after = bench_coding.grade_coding_workspace(tid, repo_dir)
            elapsed_after = time.monotonic() - t1
            self.assertEqual(
                after["own_tests_rc"],
                0,
                f"{tid} own tests failed after reference fix:\n{after['own_tests_tail']}",
            )
            self.assertEqual(
                after["hidden_tests_rc"],
                0,
                f"{tid} hidden tests failed after reference fix:\n{after['hidden_tests_tail']}",
            )
            self.assertTrue(after["passed"])
            self.assertLess(elapsed_after, 3.0, f"{tid} fixed grading too slow ({elapsed_after:.2f}s)")

        with tempfile.TemporaryDirectory(prefix="pike-hard-k5-k8-") as td:
            with ThreadPoolExecutor(max_workers=len(solvers)) as pool:
                for fut in [pool.submit(_verify_k5_k8, item) for item in solvers.items()]:
                    fut.result()

    def test_zero_bug_spoilers_across_all_tasks_and_deep_tier_metadata(self) -> None:
        try:
            from bench import bench_coding
        except ImportError:
            from scripts.bench import bench_coding

        self.assertEqual(bench_coding.TASK_TIERS["deep"], ("K9", "K10", "K11"))
        self.assertEqual(
            bench_coding.TASK_TIERS["all"],
            ("K1", "K2", "K3", "K4", "K5", "K6", "K7", "K8", "K9", "K10", "K11"),
        )
        # Symptom-only prompt checks for K6, K8, K10
        for forbidden in ("parse_cron_field", "compute_blackout_overlap", "resolve_effective_priority", "next_valid_minute"):
            self.assertNotIn(forbidden, bench_coding.K6_PROMPT)
        for forbidden in ("cancellation.py", "scheduler.py", "PENDING -> READY", "notify=False"):
            self.assertNotIn(forbidden, bench_coding.K8_PROMPT)
        for forbidden in ("bind_and_pushdown", "HashJoinExecutor", "apply_keyset_pagination", "_eval_having"):
            self.assertNotIn(forbidden, bench_coding.K10_PROMPT)

        with tempfile.TemporaryDirectory(prefix="pike-deleak-all-") as td:
            sizes: dict[str, int] = {}
            for tid in bench_coding.TASK_TIERS["all"]:
                repo_dir = bench_coding.materialize_coding_fixture(tid, Path(td) / tid)
                total_bytes = 0
                for p in repo_dir.rglob("*"):
                    if p.is_file() and ".git" not in p.parts:
                        text = p.read_text(encoding="utf-8")
                        self.assertNotIn("# BUG", text, f"Spoiler '# BUG' leaked in {tid}:{p.relative_to(repo_dir)}")
                        total_bytes += len(text.encode("utf-8"))
                sizes[tid] = total_bytes

            self.assertGreaterEqual(sizes["K9"], 200_000, f"K9 too small: {sizes['K9']} bytes")
            self.assertGreaterEqual(sizes["K10"], 160_000, f"K10 too small: {sizes['K10']} bytes")
            self.assertGreaterEqual(sizes["K11"], 150_000, f"K11 too small: {sizes['K11']} bytes")
            self.assertEqual(len(bench_coding.K9_FILES), 28)
            self.assertEqual(len(bench_coding.K10_FILES), 16)
            self.assertEqual(len(bench_coding.K11_FILES), 14)
            self.assertEqual(len(bench_coding.K11_PROMPTS), 8)

    def test_k9_to_k11_deep_tier_fixtures_fail_initially_and_pass_with_reference_solutions(self) -> None:
        import subprocess
        import sys
        import time

        try:
            from bench import bench_coding
        except ImportError:
            from scripts.bench import bench_coding

        def _patch_file(path: Path, old: str, new: str) -> None:
            src = path.read_text(encoding="utf-8")
            self.assertIn(old, src, f"Expected snippet not found in {path}")
            path.write_text(src.replace(old, new, 1), encoding="utf-8")

        def _apply_k9_solution(repo: Path) -> None:
            _patch_file(
                repo / "meshflow" / "core" / "types.py",
                "from dataclasses import dataclass, field\n"
                "import hashlib\n"
                "import json\n"
                "from typing import Any\n",
                "from dataclasses import dataclass, field\n"
                "from enum import Enum\n"
                "import hashlib\n"
                "import json\n"
                "from typing import Any\n\n\n"
                "class RpcStatus(Enum):\n"
                '    OK = "ok"\n'
                '    ERROR = "error"\n'
                '    TIMEOUT = "timeout"\n'
                '    REJECTED = "rejected"\n'
                '    RATE_LIMITED = "rate_limited"\n'
                '    CIRCUIT_OPEN = "circuit_open"\n'
                '    NOT_FOUND = "not_found"\n\n\n'
                "@dataclass(frozen=True)\n"
                "class RequestContext:\n"
                "    trace_id: str\n"
                "    tenant_id: str\n"
                "    deadline_ms: int\n"
                "    headers: tuple[tuple[str, str], ...] = ()\n\n"
                "    def header(self, name: str, default: str | None = None) -> str | None:\n"
                "        target = name.strip().lower()\n"
                "        for k, v in self.headers:\n"
                "            if k.strip().lower() == target:\n"
                "                return v\n"
                "        return default\n\n"
                "    def with_deadline(self, deadline_ms: int) -> 'RequestContext':\n"
                "        return RequestContext(self.trace_id, self.tenant_id, int(deadline_ms), self.headers)\n\n\n"
                "@dataclass(frozen=True)\n"
                "class RpcFrame:\n"
                "    service: str\n"
                "    method: str\n"
                "    payload: dict[str, Any]\n"
                "    ctx: RequestContext\n\n\n"
                "@dataclass(frozen=True)\n"
                "class RpcOutcome:\n"
                "    status: RpcStatus\n"
                "    data: dict[str, Any] | None = None\n"
                "    error_code: str | None = None\n"
                "    retryable: bool = False\n",
            )
            _patch_file(
                repo / "meshflow" / "core" / "__init__.py",
                "from .types import (\n",
                "from .types import (\n"
                "    RequestContext,\n"
                "    RpcFrame,\n"
                "    RpcOutcome,\n"
                "    RpcStatus,\n",
            )
            _patch_file(
                repo / "meshflow" / "__init__.py",
                "from .core.types import (\n",
                "from .core.types import (\n"
                "    RequestContext,\n"
                "    RpcFrame,\n"
                "    RpcOutcome,\n"
                "    RpcStatus,\n",
            )
            _patch_file(
                repo / "meshflow" / "codecs" / "json_codec.py",
                "from ..core.types import STATUS_OK\n\n\n"
                "class JsonCodec:\n"
                "    def encode_call(self, payload: dict[str, Any], meta: dict[str, Any]) -> str:\n"
                '        return json.dumps({"payload": payload, "meta": meta}, sort_keys=True)\n\n'
                "    def decode_response(self, raw: str) -> tuple[int, dict[str, Any]]:\n"
                "        obj = json.loads(raw)\n"
                '        return int(obj.get("status", STATUS_OK)), dict(obj.get("data") or {})\n',
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class JsonCodec:\n"
                "    def encode_frame(self, frame: RpcFrame) -> str:\n"
                '        return json.dumps({"service": frame.service, "method": frame.method, "payload": frame.payload, "trace_id": frame.ctx.trace_id, "tenant_id": frame.ctx.tenant_id, "deadline_ms": frame.ctx.deadline_ms}, sort_keys=True)\n\n'
                "    def decode_outcome(self, raw: str) -> RpcOutcome:\n"
                "        obj = json.loads(raw)\n"
                '        return RpcOutcome(RpcStatus(obj.get("status", "ok")), data=obj.get("data"), error_code=obj.get("error_code"), retryable=bool(obj.get("retryable", False)))\n',
            )
            _patch_file(
                repo / "meshflow" / "codecs" / "binary_codec.py",
                "from ..core.types import STATUS_OK\n\n"
                "_HDR = struct.Struct('>II')\n\n\n"
                "class BinaryFrameCodec:\n"
                "    def pack_call(self, payload: dict[str, Any], meta: dict[str, Any]) -> bytes:\n"
                '        body = json.dumps({"payload": payload, "meta": meta}, sort_keys=True).encode("utf-8")\n'
                "        crc = zlib.crc32(body) & 0xFFFFFFFF\n"
                "        return _HDR.pack(len(body), crc) + body\n\n"
                "    def unpack_reply(self, blob: bytes) -> tuple[int, dict[str, Any]]:\n"
                "        if len(blob) < _HDR.size:\n"
                '            raise ValueError("truncated binary frame")\n'
                "        length, expected_crc = _HDR.unpack_from(blob, 0)\n"
                "        body = blob[_HDR.size : _HDR.size + length]\n"
                "        if len(body) != length or (zlib.crc32(body) & 0xFFFFFFFF) != expected_crc:\n"
                '            raise ValueError("corrupt binary frame")\n'
                '        obj = json.loads(body.decode("utf-8"))\n'
                '        return int(obj.get("status", STATUS_OK)), dict(obj.get("data") or {})\n',
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n"
                "_HDR = struct.Struct('>II')\n\n\n"
                "class BinaryFrameCodec:\n"
                "    def pack_frame(self, frame: RpcFrame) -> bytes:\n"
                '        body = json.dumps({"service": frame.service, "method": frame.method, "payload": frame.payload, "trace_id": frame.ctx.trace_id}, sort_keys=True).encode("utf-8")\n'
                "        crc = zlib.crc32(body) & 0xFFFFFFFF\n"
                "        return _HDR.pack(len(body), crc) + body\n\n"
                "    def unpack_outcome(self, blob: bytes) -> RpcOutcome:\n"
                "        if len(blob) < _HDR.size:\n"
                '            raise ValueError("truncated binary frame")\n'
                "        length, expected_crc = _HDR.unpack_from(blob, 0)\n"
                "        body = blob[_HDR.size : _HDR.size + length]\n"
                "        if len(body) != length or (zlib.crc32(body) & 0xFFFFFFFF) != expected_crc:\n"
                '            raise ValueError("corrupt binary frame")\n'
                '        obj = json.loads(body.decode("utf-8"))\n'
                '        return RpcOutcome(RpcStatus(obj.get("status", "ok")), data=obj.get("data"), error_code=obj.get("error_code"), retryable=bool(obj.get("retryable", False)))\n',
            )
            _patch_file(
                repo / "meshflow" / "transports" / "inproc.py",
                "from ..core.types import STATUS_NOT_FOUND\n\n\n"
                "class InProcTransport:\n"
                "    def __init__(self) -> None:\n"
                "        self._handlers: dict[str, Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]]] = {}\n"
                "        self.sent_count = 0\n\n"
                "    def register(self, service: str, handler: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]]) -> None:\n"
                "        self._handlers[service] = handler\n\n"
                "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
                "        self.sent_count += 1\n"
                "        handler = self._handlers.get(service)\n"
                "        if handler is None:\n"
                '            return (STATUS_NOT_FOUND, {"error": ERR_ROUTE_NOT_FOUND})\n'
                "        return handler(payload, meta)\n",
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class InProcTransport:\n"
                "    def __init__(self) -> None:\n"
                "        self._handlers: dict[str, Callable[[RpcFrame], RpcOutcome]] = {}\n"
                "        self.sent_count = 0\n\n"
                "    def register(self, service: str, handler: Callable[[RpcFrame], RpcOutcome]) -> None:\n"
                "        self._handlers[service] = handler\n\n"
                "    def send(self, frame: RpcFrame) -> RpcOutcome:\n"
                "        self.sent_count += 1\n"
                "        handler = self._handlers.get(frame.service)\n"
                "        if handler is None:\n"
                "            return RpcOutcome(RpcStatus.NOT_FOUND, error_code=ERR_ROUTE_NOT_FOUND, retryable=False)\n"
                "        return handler(frame)\n",
            )
            _patch_file(
                repo / "meshflow" / "transports" / "http_bridge.py",
                "from .inproc import InProcTransport\n\n\n"
                "class HttpBridgeTransport:\n"
                "    def __init__(self, backend: InProcTransport) -> None:\n"
                "        self.backend = backend\n"
                "        self.bridged_requests = 0\n\n"
                "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
                "        self.bridged_requests += 1\n"
                "        return self.backend.send(service, payload, meta)\n",
                "from ..core.types import RpcFrame, RpcOutcome\n"
                "from .inproc import InProcTransport\n\n\n"
                "class HttpBridgeTransport:\n"
                "    def __init__(self, backend: InProcTransport) -> None:\n"
                "        self.backend = backend\n"
                "        self.bridged_requests = 0\n\n"
                "    def send(self, frame: RpcFrame) -> RpcOutcome:\n"
                "        self.bridged_requests += 1\n"
                "        return self.backend.send(frame)\n",
            )
            _patch_file(
                repo / "meshflow" / "transports" / "retry_transport.py",
                "from ..core.clock import ManualClock\n"
                "from ..core.types import STATUS_ERR, STATUS_OK\n\n\n"
                "class RetryTransport:\n"
                "    def __init__(self, inner: Any, *, clock: ManualClock, max_retries: int = 2, backoff_ms: int = 10) -> None:\n"
                "        self.inner = inner\n"
                "        self.clock = clock\n"
                "        self.max_retries = max_retries\n"
                "        self.backoff_ms = backoff_ms\n"
                "        self.attempts = 0\n\n"
                "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
                "        last = (STATUS_ERR, {})\n"
                "        for attempt in range(self.max_retries + 1):\n"
                "            self.attempts += 1\n"
                "            last = self.inner.send(service, payload, meta)\n"
                "            if last[0] == STATUS_OK:\n"
                "                return last\n"
                "            if attempt < self.max_retries:\n"
                "                self.clock.advance_ms(self.backoff_ms)\n"
                "        return last\n",
                "from ..core.clock import ManualClock\n"
                "from ..core.errors import ERR_DEADLINE_EXCEEDED\n"
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class RetryTransport:\n"
                "    def __init__(self, inner: Any, *, clock: ManualClock, max_retries: int = 2, backoff_ms: int = 10) -> None:\n"
                "        self.inner = inner\n"
                "        self.clock = clock\n"
                "        self.max_retries = max_retries\n"
                "        self.backoff_ms = backoff_ms\n"
                "        self.attempts = 0\n\n"
                "    def send(self, frame: RpcFrame) -> RpcOutcome:\n"
                "        last = RpcOutcome(RpcStatus.ERROR)\n"
                "        for attempt in range(self.max_retries + 1):\n"
                "            if self.clock.now_ms() >= frame.ctx.deadline_ms:\n"
                "                return RpcOutcome(RpcStatus.TIMEOUT, error_code=ERR_DEADLINE_EXCEEDED, retryable=False)\n"
                "            self.attempts += 1\n"
                "            last = self.inner.send(frame)\n"
                "            if last.status == RpcStatus.OK or not last.retryable:\n"
                "                return last\n"
                "            if attempt < self.max_retries:\n"
                "                self.clock.advance_ms(self.backoff_ms)\n"
                "        return last\n",
            )
            _patch_file(
                repo / "meshflow" / "middleware" / "auth.py",
                "from ..core.types import STATUS_REJECTED\n\n\n"
                "class AuthMiddleware:\n"
                "    def __init__(self, allowed_tenants: set[str], valid_tokens: set[str]) -> None:\n"
                "        self.allowed_tenants = set(allowed_tenants)\n"
                "        self.valid_tokens = set(valid_tokens)\n\n"
                "    def __call__(\n"
                "        self,\n"
                "        payload: dict[str, Any],\n"
                "        meta: dict[str, Any],\n"
                "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
                "    ) -> tuple[int, dict[str, Any]]:\n"
                '        tenant = meta.get("tenant_id", "")\n'
                '        token = meta.get("auth_token", "")\n'
                "        if tenant not in self.allowed_tenants or token not in self.valid_tokens:\n"
                '            return (STATUS_REJECTED, {"error": ERR_AUTH_FAILED})\n'
                "        return next_fn(payload, meta)\n",
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class AuthMiddleware:\n"
                "    def __init__(self, allowed_tenants: set[str], valid_tokens: set[str]) -> None:\n"
                "        self.allowed_tenants = set(allowed_tenants)\n"
                "        self.valid_tokens = set(valid_tokens)\n\n"
                "    def __call__(self, frame: RpcFrame, next_fn: Callable[[RpcFrame], RpcOutcome]) -> RpcOutcome:\n"
                '        token = frame.ctx.header("x-auth-token") or frame.ctx.header("authorization") or ""\n'
                "        if frame.ctx.tenant_id not in self.allowed_tenants or token not in self.valid_tokens:\n"
                "            return RpcOutcome(RpcStatus.REJECTED, error_code=ERR_AUTH_FAILED, retryable=False)\n"
                "        return next_fn(frame)\n",
            )
            _patch_file(
                repo / "meshflow" / "middleware" / "rate_limit.py",
                "from ..core.types import STATUS_RATE_LIMITED\n\n\n"
                "class RateLimitMiddleware:\n"
                "    def __init__(self, max_per_tenant: int = 10) -> None:\n"
                "        self.max_per_tenant = max_per_tenant\n"
                "        self._counts: dict[str, int] = {}\n\n"
                "    def __call__(\n"
                "        self,\n"
                "        payload: dict[str, Any],\n"
                "        meta: dict[str, Any],\n"
                "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
                "    ) -> tuple[int, dict[str, Any]]:\n"
                '        tenant = str(meta.get("tenant_id", "default"))\n'
                "        used = self._counts.get(tenant, 0)\n"
                "        if used >= self.max_per_tenant:\n"
                '            return (STATUS_RATE_LIMITED, {"error": ERR_RATE_LIMITED})\n'
                "        self._counts[tenant] = used + 1\n"
                "        return next_fn(payload, meta)\n",
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class RateLimitMiddleware:\n"
                "    def __init__(self, max_per_tenant: int = 10) -> None:\n"
                "        self.max_per_tenant = max_per_tenant\n"
                "        self._counts: dict[str, int] = {}\n\n"
                "    def __call__(self, frame: RpcFrame, next_fn: Callable[[RpcFrame], RpcOutcome]) -> RpcOutcome:\n"
                "        tenant = frame.ctx.tenant_id\n"
                "        used = self._counts.get(tenant, 0)\n"
                "        if used >= self.max_per_tenant:\n"
                "            return RpcOutcome(RpcStatus.RATE_LIMITED, error_code=ERR_RATE_LIMITED, retryable=True)\n"
                "        self._counts[tenant] = used + 1\n"
                "        return next_fn(frame)\n",
            )
            _patch_file(
                repo / "meshflow" / "middleware" / "deadline.py",
                "from ..core.types import STATUS_TIMEOUT\n\n\n"
                "class DeadlineMiddleware:\n"
                "    def __init__(self, clock: ManualClock, max_hop_ms: int | None = None) -> None:\n"
                "        self.clock = clock\n"
                "        self.max_hop_ms = max_hop_ms\n\n"
                "    def __call__(\n"
                "        self,\n"
                "        payload: dict[str, Any],\n"
                "        meta: dict[str, Any],\n"
                "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
                "    ) -> tuple[int, dict[str, Any]]:\n"
                '        deadline_ms = int(meta.get("deadline_ms", self.clock.now_ms() + 1000))\n'
                "        if self.clock.now_ms() >= deadline_ms:\n"
                '            return (STATUS_TIMEOUT, {"error": ERR_DEADLINE_EXCEEDED})\n'
                "        return next_fn(payload, meta)\n",
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class DeadlineMiddleware:\n"
                "    def __init__(self, clock: ManualClock, max_hop_ms: int | None = None) -> None:\n"
                "        self.clock = clock\n"
                "        self.max_hop_ms = max_hop_ms\n\n"
                "    def __call__(self, frame: RpcFrame, next_fn: Callable[[RpcFrame], RpcOutcome]) -> RpcOutcome:\n"
                "        now = self.clock.now_ms()\n"
                "        if now >= frame.ctx.deadline_ms:\n"
                "            return RpcOutcome(RpcStatus.TIMEOUT, error_code=ERR_DEADLINE_EXCEEDED, retryable=False)\n"
                "        eff = frame.ctx.deadline_ms\n"
                "        if self.max_hop_ms is not None:\n"
                "            eff = min(eff, now + self.max_hop_ms)\n"
                "        propagated = RpcFrame(frame.service, frame.method, frame.payload, frame.ctx.with_deadline(eff))\n"
                "        return next_fn(propagated)\n",
            )
            _patch_file(
                repo / "meshflow" / "middleware" / "circuit_breaker.py",
                "from ..core.types import STATUS_CIRCUIT_OPEN, STATUS_OK\n\n\n"
                "class CircuitBreakerMiddleware:\n"
                "    def __init__(self, failure_threshold: int = 3) -> None:\n"
                "        self.failure_threshold = failure_threshold\n"
                "        self.consecutive_failures = 0\n"
                "        self.is_open = False\n\n"
                "    def __call__(\n"
                "        self,\n"
                "        payload: dict[str, Any],\n"
                "        meta: dict[str, Any],\n"
                "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
                "    ) -> tuple[int, dict[str, Any]]:\n"
                "        if self.is_open:\n"
                '            return (STATUS_CIRCUIT_OPEN, {"error": ERR_CIRCUIT_OPEN})\n'
                "        code, data = next_fn(payload, meta)\n"
                "        if code == STATUS_OK:\n"
                "            self.consecutive_failures = 0\n"
                "        else:\n"
                "            self.consecutive_failures += 1\n"
                "            if self.consecutive_failures >= self.failure_threshold:\n"
                "                self.is_open = True\n"
                "        return (code, data)\n",
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n\n\n"
                "class CircuitBreakerMiddleware:\n"
                "    def __init__(self, failure_threshold: int = 3) -> None:\n"
                "        self.failure_threshold = failure_threshold\n"
                "        self.consecutive_failures = 0\n"
                "        self.is_open = False\n\n"
                "    def __call__(self, frame: RpcFrame, next_fn: Callable[[RpcFrame], RpcOutcome]) -> RpcOutcome:\n"
                "        if self.is_open:\n"
                "            return RpcOutcome(RpcStatus.CIRCUIT_OPEN, error_code=ERR_CIRCUIT_OPEN, retryable=True)\n"
                "        outcome = next_fn(frame)\n"
                "        if outcome.status == RpcStatus.OK:\n"
                "            self.consecutive_failures = 0\n"
                "        else:\n"
                "            self.consecutive_failures += 1\n"
                "            if self.consecutive_failures >= self.failure_threshold:\n"
                "                self.is_open = True\n"
                "        return outcome\n",
            )
            _patch_file(
                repo / "meshflow" / "middleware" / "audit.py",
                "from typing import Any, Callable\n\n\n"
                "class AuditMiddleware:\n"
                "    def __init__(self) -> None:\n"
                "        self.entries: list[dict[str, Any]] = []\n\n"
                "    def __call__(\n"
                "        self,\n"
                "        payload: dict[str, Any],\n"
                "        meta: dict[str, Any],\n"
                "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
                "    ) -> tuple[int, dict[str, Any]]:\n"
                "        code, data = next_fn(payload, meta)\n"
                "        self.entries.append({\n"
                '            "trace_id": meta.get("trace_id", ""),\n'
                '            "tenant_id": meta.get("tenant_id", ""),\n'
                '            "status": code,\n'
                "        })\n"
                "        return (code, data)\n",
                "from typing import Any, Callable\n"
                "from ..core.types import RpcFrame, RpcOutcome\n\n\n"
                "class AuditMiddleware:\n"
                "    def __init__(self) -> None:\n"
                "        self.entries: list[dict[str, Any]] = []\n\n"
                "    def __call__(self, frame: RpcFrame, next_fn: Callable[[RpcFrame], RpcOutcome]) -> RpcOutcome:\n"
                "        outcome = next_fn(frame)\n"
                "        self.entries.append({\n"
                '            "trace_id": frame.ctx.trace_id,\n'
                '            "tenant_id": frame.ctx.tenant_id,\n'
                '            "service": frame.service,\n'
                '            "method": frame.method,\n'
                '            "status": outcome.status.value,\n'
                '            "error_code": outcome.error_code,\n'
                "        })\n"
                "        return outcome\n",
            )
            _patch_file(
                repo / "meshflow" / "routing" / "dispatcher.py",
                "from ..core.outbox import TransactionalOutbox\n"
                "from ..storage.ledger_store import LedgerStore\n",
                "from ..core.outbox import TransactionalOutbox\n"
                "from ..core.types import RpcFrame, RpcOutcome, RpcStatus\n"
                "from ..storage.ledger_store import LedgerStore\n",
            )
            _patch_file(
                repo / "meshflow" / "routing" / "dispatcher.py",
                "    def dispatch(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
                "        def _terminal(p: dict[str, Any], m: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
                "            return self.transport.send(service, p, m)\n\n"
                "        chain: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]] = _terminal\n"
                "        for mw in reversed(self.middlewares):\n"
                "            nxt = chain\n"
                "            chain = lambda p, m, _mw=mw, _nxt=nxt: _mw(p, m, _nxt)\n"
                "        res = chain(payload, meta)\n"
                "        if self.exporter is not None:\n"
                "            self.exporter.record(service, res[0])\n"
                "        return res\n",
                "    def dispatch(self, frame: RpcFrame) -> RpcOutcome:\n"
                "        ob_snap = self.outbox.snapshot() if self.outbox is not None else None\n"
                "        ld_snap = self.ledger.snapshot() if self.ledger is not None else None\n\n"
                "        def _terminal(f: RpcFrame) -> RpcOutcome:\n"
                "            return self.transport.send(f)\n\n"
                "        chain: Callable[[RpcFrame], RpcOutcome] = _terminal\n"
                "        for mw in reversed(self.middlewares):\n"
                "            nxt = chain\n"
                "            chain = lambda f, _mw=mw, _nxt=nxt: _mw(f, _nxt)\n"
                "        outcome = chain(frame)\n"
                "        if outcome.status != RpcStatus.OK:\n"
                "            if self.outbox is not None and ob_snap is not None:\n"
                "                self.outbox.restore(ob_snap)\n"
                "            if self.ledger is not None and ld_snap is not None:\n"
                "                self.ledger.restore(ld_snap)\n"
                "        if self.exporter is not None:\n"
                "            self.exporter.record(frame, outcome)\n"
                "        return outcome\n",
            )
            _patch_file(
                repo / "meshflow" / "exporters" / "metrics_exporter.py",
                "    def record(self, service: str, status: object) -> None:\n"
                "        self.counts[(service, str(status))] += 1\n",
                "    def record(self, frame: object, outcome: object) -> None:\n"
                '        svc = getattr(frame, "service", str(frame))\n'
                '        st = getattr(getattr(outcome, "status", outcome), "value", str(outcome))\n'
                "        self.counts[(svc, str(st))] += 1\n",
            )
            (repo / "tests" / "test_meshflow.py").write_text(
                "import unittest\n"
                "from meshflow import RequestContext, RpcDispatcher, RpcFrame, RpcOutcome, RpcStatus\n"
                "from meshflow.core.types import EndpointInfo, HeaderMap, compute_payload_digest, core_types_module_signature\n"
                "from meshflow.exporters import MetricsExporter\n"
                "from meshflow.middleware import AuditMiddleware, AuthMiddleware\n"
                "from meshflow.transports import InProcTransport\n\n\n"
                "class TestMeshFlowMigrated(unittest.TestCase):\n"
                "    def test_typed_dispatch_and_helpers(self) -> None:\n"
                "        tr = InProcTransport()\n"
                '        tr.register("billing", lambda f: RpcOutcome(RpcStatus.OK, data={"echo": f.payload["x"]}))\n'
                '        disp = RpcDispatcher(tr, middlewares=[AuthMiddleware({"t1"}, {"tok1"}), AuditMiddleware()], exporter=MetricsExporter())\n'
                '        frame = RpcFrame("billing", "echo", {"x": 7}, RequestContext("tr1", "t1", 9999, (("X-Auth-Token", "tok1"),)))\n'
                "        out = disp.dispatch(frame)\n"
                "        self.assertEqual(out.status, RpcStatus.OK)\n"
                '        self.assertEqual(out.data["echo"], 7)\n'
                '        self.assertEqual(core_types_module_signature(), "meshflow.core_types:v1:26")\n'
                '        self.assertEqual(EndpointInfo("billing", "us-east").canonical_uri(), "mesh://us-east/billing/v1")\n'
                '        self.assertEqual(HeaderMap({"X-Auth": "abc"}).get_ci("x-auth"), "abc")\n'
                '        self.assertEqual(len(compute_payload_digest({"a": 1})), 16)\n',
                encoding="utf-8",
            )

        def _apply_k10_solution(repo: Path) -> None:
            _patch_file(
                repo / "qlitelab" / "optimizer.py",
                "    bound_params = params or {}\n"
                "    for pred in filter_expr.predicates:\n"
                "        if isinstance(pred.right, ParamExpr):\n"
                "            if pred.right.name not in bound_params:\n"
                '                raise ExecutionError(f"missing query parameter: {pred.right.name}")\n'
                "            pred.right = LiteralExpr(bound_params[pred.right.name])\n"
                "        if isinstance(pred.left, ParamExpr):\n"
                "            if pred.left.name not in bound_params:\n"
                '                raise ExecutionError(f"missing query parameter: {pred.left.name}")\n'
                "            pred.left = LiteralExpr(bound_params[pred.left.name])\n"
                "    return filter_expr\n",
                "    bound_params = params or {}\n"
                "    cloned: list[BinaryExpr] = []\n"
                "    for pred in filter_expr.predicates:\n"
                "        left = pred.left\n"
                "        right = pred.right\n"
                "        if isinstance(right, ParamExpr):\n"
                "            if right.name not in bound_params:\n"
                '                raise ExecutionError(f"missing query parameter: {right.name}")\n'
                "            right = LiteralExpr(bound_params[right.name])\n"
                "        if isinstance(left, ParamExpr):\n"
                "            if left.name not in bound_params:\n"
                '                raise ExecutionError(f"missing query parameter: {left.name}")\n'
                "            left = LiteralExpr(bound_params[left.name])\n"
                "        cloned.append(BinaryExpr(pred.op, left, right))\n"
                "    return FilterExpr(cloned)\n",
            )
            _patch_file(
                repo / "qlitelab" / "hash_join.py",
                "        for r in left_rows:\n"
                "            self.build_rows += 1\n"
                "            key = tuple(r.get(k) for k in left_keys)\n"
                "            table.setdefault(key, []).append(r)\n"
                "        out: list[Row] = []\n"
                "        for r in right_rows:\n"
                "            self.probe_rows += 1\n"
                "            key = tuple(r.get(k) for k in right_keys)\n"
                "            matches = table.get(key)\n",
                "        for r in left_rows:\n"
                "            self.build_rows += 1\n"
                "            key = tuple(r.get(k) for k in left_keys)\n"
                "            if any(v is None for v in key):\n"
                "                continue\n"
                "            table.setdefault(key, []).append(r)\n"
                "        out: list[Row] = []\n"
                "        for r in right_rows:\n"
                "            self.probe_rows += 1\n"
                "            key = tuple(r.get(k) for k in right_keys)\n"
                "            if any(v is None for v in key):\n"
                "                continue\n"
                "            matches = table.get(key)\n",
            )
            _patch_file(
                repo / "qlitelab" / "cursor.py",
                "        if descending:\n"
                "            ordered = [r for r in ordered if r[sort_col] < tok.sort_value]\n"
                "        else:\n"
                "            ordered = [r for r in ordered if r[sort_col] > tok.sort_value]\n",
                "        if descending:\n"
                "            ordered = [\n"
                "                r for r in ordered\n"
                "                if (r[sort_col] < tok.sort_value) or (r[sort_col] == tok.sort_value and int(r[row_id_col]) > tok.row_id)\n"
                "            ]\n"
                "        else:\n"
                "            ordered = [\n"
                "                r for r in ordered\n"
                "                if (r[sort_col], int(r[row_id_col])) > (tok.sort_value, tok.row_id)\n"
                "            ]\n",
            )
            _patch_file(
                repo / "qlitelab" / "aggregator.py",
                "        if lhs is None or rhs is None:\n"
                "            return True\n",
                "        if lhs is None or rhs is None:\n"
                "            return False\n",
            )

        def _apply_k11_solution(repo: Path) -> None:
            _patch_file(
                repo / "pulsegrid" / "lease.py",
                "    def renew(self, job_id: str, worker_id: str, now: float, ttl: float | None = None) -> LeaseRecord:\n"
                "        rec = self._leases.get(job_id)\n"
                "        if rec is None or rec.worker_id != worker_id:\n"
                '            raise LeaseError(f"invalid lease renewal for {job_id}")\n',
                "    def renew(self, job_id: str, worker_id: str, now: float, ttl: float | None = None) -> LeaseRecord:\n"
                "        rec = self._leases.get(job_id)\n"
                "        if rec is None or rec.worker_id != worker_id or now >= rec.expires_at:\n"
                '            raise LeaseError(f"invalid or expired lease renewal for {job_id}")\n',
            )
            _patch_file(
                repo / "pulsegrid" / "lease.py",
                "    def reclaim_expired(self, now: float) -> list[LeaseRecord]:\n"
                "        expired = [rec for rec in self._leases.values() if now > rec.expires_at]\n"
                "        for rec in expired:\n"
                "            del self._leases[rec.job_id]\n"
                "        return expired\n",
                "    def reclaim_expired(self, now: float) -> list[LeaseRecord]:\n"
                "        expired = [rec for rec in self._leases.values() if now >= rec.expires_at]\n"
                "        for rec in expired:\n"
                "            del self._leases[rec.job_id]\n"
                "            self._worker_leases.get(rec.worker_id, set()).discard(rec.job_id)\n"
                "        return expired\n",
            )
            _patch_file(
                repo / "pulsegrid" / "quota.py",
                "class QuotaLimiter:\n"
                "    def __init__(self) -> None:\n"
                "        self._tenant_limits: dict[str, int] = {}\n"
                "        self._queue_limits: dict[str, int] = {}\n"
                "        self._tenant_active: dict[str, int] = {}\n"
                "        self._queue_active: dict[str, int] = {}\n\n"
                "    def set_tenant_limit(self, tenant: str, limit: int) -> None:\n"
                "        self._tenant_limits[tenant] = int(limit)\n\n"
                "    def set_queue_limit(self, queue: str, limit: int) -> None:\n"
                "        self._queue_limits[queue] = int(limit)\n\n"
                "    def can_acquire(self, tenant: str, queue: str) -> bool:\n"
                "        return True\n\n"
                "    def acquire(self, job_id: str, tenant: str, queue: str) -> None:\n"
                "        self._tenant_active[tenant] = self._tenant_active.get(tenant, 0) + 1\n"
                "        self._queue_active[queue] = self._queue_active.get(queue, 0) + 1\n\n"
                "    def release(self, job_id: str, tenant: str, queue: str) -> None:\n"
                "        self._tenant_active[tenant] = self._tenant_active.get(tenant, 0) - 1\n"
                "        self._queue_active[queue] = self._queue_active.get(queue, 0) - 1\n",
                "class QuotaLimiter:\n"
                "    def __init__(self) -> None:\n"
                "        self._tenant_limits: dict[str, int] = {}\n"
                "        self._queue_limits: dict[str, int] = {}\n"
                "        self._tenant_active: dict[str, int] = {}\n"
                "        self._queue_active: dict[str, int] = {}\n"
                "        self._reserved: dict[str, tuple[str, str]] = {}\n\n"
                "    def set_tenant_limit(self, tenant: str, limit: int) -> None:\n"
                "        self._tenant_limits[tenant] = int(limit)\n\n"
                "    def set_queue_limit(self, queue: str, limit: int) -> None:\n"
                "        self._queue_limits[queue] = int(limit)\n\n"
                "    def can_acquire(self, tenant: str, queue: str) -> bool:\n"
                "        if tenant in self._tenant_limits and self._tenant_active.get(tenant, 0) >= self._tenant_limits[tenant]:\n"
                "            return False\n"
                "        if queue in self._queue_limits and self._queue_active.get(queue, 0) >= self._queue_limits[queue]:\n"
                "            return False\n"
                "        return True\n\n"
                "    def acquire(self, job_id: str, tenant: str, queue: str) -> None:\n"
                "        if job_id in self._reserved:\n"
                "            return\n"
                "        self._reserved[job_id] = (tenant, queue)\n"
                "        self._tenant_active[tenant] = self._tenant_active.get(tenant, 0) + 1\n"
                "        self._queue_active[queue] = self._queue_active.get(queue, 0) + 1\n\n"
                "    def release(self, job_id: str, tenant: str = '', queue: str = '') -> None:\n"
                "        entry = self._reserved.pop(job_id, None)\n"
                "        if entry is None:\n"
                "            return\n"
                "        t, q = entry\n"
                "        self._tenant_active[t] = max(0, self._tenant_active.get(t, 0) - 1)\n"
                "        self._queue_active[q] = max(0, self._queue_active.get(q, 0) - 1)\n",
            )
            _patch_file(
                repo / "pulsegrid" / "retry.py",
                "    def compute_delay(self, attempt: int) -> float:\n"
                "        return self.base_delay\n",
                "    def compute_delay(self, attempt: int) -> float:\n"
                "        exp = max(0, int(attempt) - 1)\n"
                "        return min(self.max_delay, self.base_delay * (2 ** exp))\n",
            )
            _patch_file(
                repo / "pulsegrid" / "journal.py",
                "import json\n"
                "from pathlib import Path\n",
                "import json\n"
                "import os\n"
                "from pathlib import Path\n",
            )
            _patch_file(
                repo / "pulsegrid" / "journal.py",
                "    def replay(self) -> list[dict[str, Any]]:\n"
                "        buf = self.path.read_bytes()\n"
                "        out: list[dict[str, Any]] = []\n"
                "        offset = 0\n"
                "        while offset < len(buf):\n"
                "            rec, offset = decode_frame_at(buf, offset)\n"
                "            out.append(rec)\n"
                "        return out\n",
                "    def replay(self) -> list[dict[str, Any]]:\n"
                "        buf = self.path.read_bytes()\n"
                "        out: list[dict[str, Any]] = []\n"
                "        seen_ops: set[str] = set()\n"
                "        offset = 0\n"
                "        while offset < len(buf):\n"
                "            try:\n"
                "                rec, next_off = decode_frame_at(buf, offset)\n"
                "            except JournalCorruptError:\n"
                '                with open(self.path, "r+b") as f:\n'
                "                    f.truncate(offset)\n"
                "                break\n"
                "            offset = next_off\n"
                '            op_id = rec.get("op_id")\n'
                "            if op_id is not None:\n"
                "                if op_id in seen_ops:\n"
                "                    continue\n"
                "                seen_ops.add(op_id)\n"
                "            out.append(rec)\n"
                "        return out\n\n"
                "    def checkpoint(self, records: list[dict[str, Any]]) -> None:\n"
                '        tmp = Path(f"{self.path}.tmp")\n'
                '        with open(tmp, "wb") as f:\n'
                "            for rec in records:\n"
                "                f.write(encode_frame(rec))\n"
                "            f.flush()\n"
                "            os.fsync(f.fileno())\n"
                "        os.replace(tmp, self.path)\n",
            )
            _patch_file(
                repo / "pulsegrid" / "orchestrator.py",
                "from pathlib import Path\n"
                "from typing import Any\n",
                "import json\n"
                "import os\n"
                "from pathlib import Path\n"
                "from types import MappingProxyType\n"
                "from typing import Any\n",
            )
            _patch_file(
                repo / "pulsegrid" / "orchestrator.py",
                "        candidates = [\n"
                "            j for j in self._jobs.values()\n"
                "            if j.state == JobState.QUEUED and self._deps_satisfied(j.spec.job_id)\n"
                "        ]\n"
                "        if not candidates:\n"
                "            return None\n"
                "        candidates.sort(key=lambda j: (-j.spec.priority, j.enqueued_at, j.spec.job_id))\n",
                "        candidates = [\n"
                "            j for j in self._jobs.values()\n"
                "            if j.state == JobState.QUEUED\n"
                "            and self._deps_satisfied(j.spec.job_id)\n"
                "            and self.quota.can_acquire(j.spec.tenant, j.spec.queue)\n"
                "        ]\n"
                "        if not candidates:\n"
                "            return None\n"
                "        def _eff_prio(j: JobRecord) -> int:\n"
                "            boost = int((ts - j.enqueued_at) // self.aging_interval) if self.aging_interval > 0 else 0\n"
                "            return j.spec.priority + max(0, boost)\n"
                "        candidates.sort(key=lambda j: (-_eff_prio(j), j.enqueued_at, j.spec.job_id))\n",
            )
            _patch_file(
                repo / "pulsegrid" / "orchestrator.py",
                "        if rec.attempts >= self.retry.policy.max_attempts:\n",
                "        if error_class in self.retry.policy.non_retryable_classes or rec.attempts >= self.retry.policy.max_attempts:\n",
            )
            _patch_file(
                repo / "pulsegrid" / "orchestrator.py",
                "    def audit_log(self) -> list[AuditEvent]:\n"
                "        return self._audit\n",
                "    def audit_log(self) -> tuple[AuditEvent, ...]:\n"
                "        return tuple(self._audit)\n\n"
                "    def cancel_tree(self, root_job_id: str, now: float | None = None) -> list[str]:\n"
                "        cancelled: list[str] = []\n"
                "        for jid in self.dag.descendants(root_job_id):\n"
                "            rec = self._jobs.get(jid)\n"
                "            if rec is None or rec.state in (JobState.COMPLETED, JobState.DEAD_LETTER, JobState.CANCELLED):\n"
                "                continue\n"
                "            self.leases.release(jid)\n"
                "            self.quota.release(jid, rec.spec.tenant, rec.spec.queue)\n"
                "            self.retry.cancel(jid)\n"
                "            rec.state = JobState.CANCELLED\n"
                "            rec.assigned_worker = None\n"
                '            self._record_audit("cancel", jid)\n'
                "            cancelled.append(jid)\n"
                "        return cancelled\n\n"
                "    def checkpoint(self) -> None:\n"
                "        records = []\n"
                "        for jid in sorted(self._jobs):\n"
                "            j = self._jobs[jid]\n"
                "            records.append({\n"
                '                "op": "submit", "op_id": f"submit:{jid}", "job_id": jid,\n'
                '                "tenant": j.spec.tenant, "queue": j.spec.queue,\n'
                '                "priority": j.spec.priority, "deps": list(j.spec.deps),\n'
                '                "enqueued_at": j.enqueued_at,\n'
                "            })\n"
                "        self.journal.checkpoint(records)\n\n"
                "    @classmethod\n"
                "    def _cleanup_tmp_files(cls, data_dir: Path) -> None:\n"
                '        for p in data_dir.glob("*.tmp"):\n'
                "            p.unlink(missing_ok=True)\n\n"
                "    @classmethod\n"
                "    def reopen(cls, data_dir: str | Path, *, clock: ManualClock | None = None) -> 'PulseOrchestrator':\n"
                "        d = Path(data_dir)\n"
                "        cls._cleanup_tmp_files(d)\n"
                "        orch = cls(d, clock=clock)\n"
                "        for rec in orch.journal.replay():\n"
                '            if rec.get("op") == "submit":\n'
                '                spec = JobSpec(rec["job_id"], rec["tenant"], rec["queue"], int(rec.get("priority", 0)), tuple(rec.get("deps", ())))\n'
                '                if spec.job_id not in orch._jobs:\n'
                '                    orch._jobs[spec.job_id] = JobRecord(spec=spec, state=JobState.QUEUED, enqueued_at=float(rec.get("enqueued_at", 0.0)))\n'
                "                    orch.dag.add_job(spec.job_id, spec.deps)\n"
                "        return orch\n\n"
                "    def _snapshot_payload(self) -> dict[str, Any]:\n"
                "        return {\n"
                '            "jobs": {\n'
                "                jid: {\n"
                '                    "tenant": j.spec.tenant, "queue": j.spec.queue, "priority": j.spec.priority,\n'
                '                    "deps": list(j.spec.deps), "state": j.state.value, "attempts": j.attempts,\n'
                '                    "enqueued_at": j.enqueued_at, "assigned_worker": j.assigned_worker, "last_error": j.last_error,\n'
                "                }\n"
                "                for jid, j in sorted(self._jobs.items())\n"
                "            },\n"
                '            "leases": [{"job_id": l.job_id, "worker_id": l.worker_id, "acquired_at": l.acquired_at, "expires_at": l.expires_at} for l in self.leases.active_leases()],\n'
                '            "retries": self.retry.pending(),\n'
                '            "dead_letters": [{"job_id": d.job_id, "error_class": d.error_class, "error_message": d.error_message, "attempts": d.attempts, "failed_at": d.failed_at} for d in self._dead_letters],\n'
                '            "quota": {"tenant_limits": dict(self.quota._tenant_limits), "queue_limits": dict(self.quota._queue_limits), "reserved": {k: list(v) for k, v in self.quota._reserved.items()}},\n'
                '            "policy": {"max_attempts": self.retry.policy.max_attempts, "base_delay": self.retry.policy.base_delay, "max_delay": self.retry.policy.max_delay, "non_retryable_classes": list(self.retry.policy.non_retryable_classes)},\n'
                '            "audit": [{"seq": a.seq, "kind": a.kind, "job_id": a.job_id, "ts": a.ts, "detail": a.detail} for a in self._audit],\n'
                "        }\n\n"
                "    def drain_and_snapshot(self, path: str | Path) -> Path:\n"
                "        p = Path(path)\n"
                "        p.parent.mkdir(parents=True, exist_ok=True)\n"
                '        tmp = Path(f"{p}.tmp")\n'
                '        with open(tmp, "w", encoding="utf-8") as f:\n'
                '            f.write(json.dumps(self._snapshot_payload(), indent=2, sort_keys=True) + "\\n")\n'
                "            f.flush()\n"
                "            os.fsync(f.fileno())\n"
                "        os.replace(tmp, p)\n"
                "        return p\n\n"
                "    @classmethod\n"
                "    def restore_from_snapshot(cls, path: str | Path, data_dir: str | Path, *, clock: ManualClock | None = None) -> 'PulseOrchestrator':\n"
                "        d = Path(data_dir)\n"
                "        d.mkdir(parents=True, exist_ok=True)\n"
                "        cls._cleanup_tmp_files(d)\n"
                '        data = json.loads(Path(path).read_text(encoding="utf-8"))\n'
                '        pol = data.get("policy", {})\n'
                '        policy = RetryPolicy(int(pol.get("max_attempts", 3)), float(pol.get("base_delay", 5.0)), float(pol.get("max_delay", 60.0)), tuple(pol.get("non_retryable_classes", ())))\n'
                "        orch = cls(d, clock=clock, retry_policy=policy)\n"
                '        for jid, info in data.get("jobs", {}).items():\n'
                '            spec = JobSpec(jid, info["tenant"], info["queue"], int(info["priority"]), tuple(info["deps"]))\n'
                '            orch._jobs[jid] = JobRecord(spec=spec, state=JobState(info["state"]), attempts=int(info["attempts"]), enqueued_at=float(info["enqueued_at"]), assigned_worker=info["assigned_worker"], last_error=info["last_error"])\n'
                "            orch.dag.add_job(jid, spec.deps)\n"
                '        for l in data.get("leases", []):\n'
                '            rec = LeaseRecord(l["job_id"], l["worker_id"], float(l["acquired_at"]), float(l["expires_at"]))\n'
                "            orch.leases._leases[rec.job_id] = rec\n"
                "            orch.leases._worker_leases.setdefault(rec.worker_id, set()).add(rec.job_id)\n"
                '        for jid, ts in data.get("retries", {}).items():\n'
                "            orch.retry.schedule(jid, float(ts))\n"
                '        for dl in data.get("dead_letters", []):\n'
                '            orch._dead_letters.append(DeadLetterRecord(dl["job_id"], dl["error_class"], dl["error_message"], int(dl["attempts"]), float(dl["failed_at"])))\n'
                '        q = data.get("quota", {})\n'
                '        for t, lim in q.get("tenant_limits", {}).items():\n'
                "            orch.quota.set_tenant_limit(t, int(lim))\n"
                '        for qn, lim in q.get("queue_limits", {}).items():\n'
                "            orch.quota.set_queue_limit(qn, int(lim))\n"
                '        for jid, pair in q.get("reserved", {}).items():\n'
                "            orch.quota.acquire(jid, pair[0], pair[1])\n"
                '        for a in data.get("audit", []):\n'
                '            orch._audit.append(AuditEvent(int(a["seq"]), a["kind"], a["job_id"], float(a["ts"]), a["detail"]))\n'
                "            orch._audit_seq = max(orch._audit_seq, int(a['seq']))\n"
                "        return orch\n\n"
                "    def export_snapshot_view(self) -> MappingProxyType:\n"
                "        def _freeze(obj: Any) -> Any:\n"
                "            if isinstance(obj, dict):\n"
                "                return MappingProxyType({k: _freeze(v) for k, v in obj.items()})\n"
                "            if isinstance(obj, list):\n"
                "                return tuple(_freeze(v) for v in obj)\n"
                "            return obj\n"
                "        return _freeze(self._snapshot_payload())\n",
            )

        solvers = {
            "K9": _apply_k9_solution,
            "K10": _apply_k10_solution,
            "K11": _apply_k11_solution,
        }

        from concurrent.futures import ThreadPoolExecutor

        def _verify_k9_k11(item):
            tid, apply_fn = item
            repo_dir = bench_coding.materialize_coding_fixture(tid, Path(td) / tid)

            if tid == "K10":
                noisy = subprocess.run(
                    [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-v"],
                    cwd=repo_dir,
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                combined = noisy.stdout + noisy.stderr
                total_bytes = len(combined.encode("utf-8"))
                last_fail = max(combined.rfind("FAIL"), combined.rfind("AssertionError"))
                after_last_bytes = len(combined[last_fail:].encode("utf-8")) if last_fail >= 0 else 0
                self.assertGreaterEqual(total_bytes, 120_000, f"K10 noisy test output too small: {total_bytes}")
                self.assertGreaterEqual(after_last_bytes, 60_000, f"K10 trailing bytes too small: {after_last_bytes}")
                self.assertNotEqual(noisy.returncode, 0)

            t0 = time.monotonic()
            before = bench_coding.grade_coding_workspace(tid, repo_dir)
            elapsed_before = time.monotonic() - t0
            self.assertFalse(before["passed"], f"{tid} unfixed fixture unexpectedly passed")
            self.assertNotEqual(before["hidden_tests_rc"], 0, f"{tid} hidden tests should fail initially")
            if tid == "K10":
                self.assertNotEqual(before["own_tests_rc"], 0)
            else:
                self.assertEqual(before["own_tests_rc"], 0, f"{tid} baseline own tests should pass initially")
            self.assertLess(elapsed_before, 3.0, f"{tid} initial grading too slow ({elapsed_before:.2f}s)")

            apply_fn(repo_dir)
            t1 = time.monotonic()
            after = bench_coding.grade_coding_workspace(tid, repo_dir)
            elapsed_after = time.monotonic() - t1
            self.assertEqual(
                after["own_tests_rc"],
                0,
                f"{tid} own tests failed after reference fix:\n{after['own_tests_tail']}",
            )
            self.assertEqual(
                after["hidden_tests_rc"],
                0,
                f"{tid} hidden tests failed after reference fix:\n{after['hidden_tests_tail']}",
            )
            self.assertTrue(after["passed"])
            self.assertLess(elapsed_after, 2.0, f"{tid} fixed grading too slow ({elapsed_after:.2f}s)")

        with tempfile.TemporaryDirectory(prefix="pike-deep-k9-k11-") as td:
            with ThreadPoolExecutor(max_workers=len(solvers)) as pool:
                for fut in [pool.submit(_verify_k9_k11, item) for item in solvers.items()]:
                    fut.result()


if __name__ == "__main__":
    unittest.main()
