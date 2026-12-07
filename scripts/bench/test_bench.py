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


if __name__ == "__main__":
    unittest.main()
