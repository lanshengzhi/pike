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
        self.assertEqual([a.arm_id for a in arms_default], ["pike_default", "pi_default", "pi_aligned"])
        self.assertIn("+grep,+find", arms_default[2].extra_args)

        arms_cm = bench_coding.build_coding_arms(include_codemode=True)
        self.assertEqual(
            [a.arm_id for a in arms_cm],
            ["pike_default", "pi_default", "pi_aligned", "pike_codemode", "pi_codemode"],
        )

        # Trial order alternation rotates the arm sequence cleanly
        rot0 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 0)]
        rot1 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 1)]
        rot2 = [a.arm_id for a in bench_coding.rotate_arms_for_trial(arms_default, 2)]
        self.assertEqual(rot0, ["pike_default", "pi_default", "pi_aligned"])
        self.assertEqual(rot1, ["pi_default", "pi_aligned", "pike_default"])
        self.assertEqual(rot2, ["pi_aligned", "pike_default", "pi_default"])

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


if __name__ == "__main__":
    unittest.main()
