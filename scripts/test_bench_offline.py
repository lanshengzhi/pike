#!/usr/bin/env python3
"""Offline unit tests for scripts/bench_offline.py."""
import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import bench_offline as bench  # noqa: E402


class BenchOfflineTest(unittest.TestCase):
    def test_count_repo_loc_computes_dual_metrics_and_excludes_fixtures(self):
        with tempfile.TemporaryDirectory(prefix='pike-loc-test-') as tmp:
            root = pathlib.Path(tmp)
            (root / 'src' / 'support').mkdir(parents=True)
            (root / 'include' / 'pike' / 'support').mkdir(parents=True)
            (root / 'tests' / 'support').mkdir(parents=True)
            (root / 'tests' / 'fixtures').mkdir(parents=True)
            (root / 'scripts').mkdir(parents=True)
            (root / 'cmake').mkdir(parents=True)

            (root / 'src' / 'support' / 'A.cpp').write_text('a\nb\nc\n', encoding='utf-8')
            (root / 'include' / 'pike' / 'support' / 'A.hpp').write_text('h1\nh2\n', encoding='utf-8')
            (root / 'tests' / 'support' / 'ATest.cpp').write_text('t1\nt2\nt3\nt4\n', encoding='utf-8')
            (root / 'tests' / 'fixtures' / 'ignored.cpp').write_text('x\ny\nz\n', encoding='utf-8')
            (root / 'scripts' / 'tool.py').write_text('p1\np2\n', encoding='utf-8')
            (root / 'scripts' / 'check.sh').write_text('s1\n', encoding='utf-8')
            (root / 'cmake' / 'Opts.cmake').write_text('c1\nc2\nc3\n', encoding='utf-8')
            (root / 'CMakeLists.txt').write_text('m1\nm2\n', encoding='utf-8')

            loc = bench.count_repo_loc(root)
            self.assertEqual(loc['src_files'], 1)
            self.assertEqual(loc['src_loc'], 3)
            self.assertEqual(loc['include_files'], 1)
            self.assertEqual(loc['include_loc'], 2)
            self.assertEqual(loc['production_files'], 2)
            self.assertEqual(loc['production_loc'], 5)
            self.assertEqual(loc['tests_files'], 1)
            self.assertEqual(loc['tests_loc'], 4)
            self.assertEqual(loc['scripts_cmake_files'], 4)
            self.assertEqual(loc['scripts_cmake_loc'], 8)
            self.assertEqual(loc['total_loc'], 17)

    def test_parse_doctest_summary_extracts_case_and_assertion_counts(self):
        output = (
            '[doctest] doctest version is "2.4.11"\n'
            '[doctest] run with "--help" for options\n'
            '===============================================================================\n'
            '[doctest] test cases:  312 |  312 passed | 0 failed | 0 skipped\n'
            '[doctest] assertions: 5421 | 5421 passed | 0 failed |\n'
            '[doctest] Status: SUCCESS!\n'
        )
        parsed = bench.parse_doctest_summary(output)
        self.assertIsNotNone(parsed)
        self.assertEqual(parsed['test_cases_total'], 312)
        self.assertEqual(parsed['test_cases_passed'], 312)
        self.assertEqual(parsed['test_cases_failed'], 0)
        self.assertEqual(parsed['assertions_total'], 5421)
        self.assertEqual(parsed['assertions_passed'], 5421)
        self.assertEqual(parsed['assertions_failed'], 0)

    def test_parse_doctest_summary_returns_none_when_incomplete(self):
        self.assertIsNone(bench.parse_doctest_summary('no summary here\n'))

    def test_run_with_wait4_reports_non_null_peak_rss_on_linux(self):
        res = bench.run_with_wait4([sys.executable, '-c', 'print("hello")'])
        self.assertEqual(res['exit_code'], 0)
        self.assertEqual(res['stdout'].strip(), 'hello')
        self.assertGreater(res['wall_ms'], 0.0)
        self.assertIsNotNone(res['peak_rss_kb'])
        self.assertGreater(res['peak_rss_kb'], 0)

    def test_measure_startup_computes_median_latency_and_non_null_rss(self):
        stats = bench.measure_startup([sys.executable, '-c', 'pass'], runs=5, warmup=1)
        self.assertEqual(stats['runs'], 5)
        self.assertGreater(stats['median_ms'], 0.0)
        self.assertGreaterEqual(stats['max_ms'], stats['min_ms'])
        self.assertIsNotNone(stats['peak_rss_kb'])
        self.assertGreater(stats['peak_rss_kb'], 0)
        self.assertGreater(stats['peak_rss_mib'], 0.0)

    def test_parse_pike_bench_json_validates_all_six_benchmarks(self):
        raw = json.dumps({
            'benchmarks': [
                {'name': name, 'unit': 'us/op', 'median_us': 12.5, 'median_value': 12.5, 'iterations': 10}
                for name in bench.REQUIRED_BENCHMARKS
            ],
        })
        parsed = bench.parse_pike_bench_json(raw)
        self.assertEqual(set(parsed.keys()), set(bench.REQUIRED_BENCHMARKS))
        self.assertAlmostEqual(parsed['json_parse_write']['median_us'], 12.5)

        incomplete = json.dumps({'benchmarks': [{'name': 'json_parse_write', 'unit': 'us/op', 'median_us': 1.0}]})
        with self.assertRaises(ValueError):
            bench.parse_pike_bench_json(incomplete)

    def test_format_markdown_row_renders_all_baseline_columns(self):
        report = {
            'git_sha': 'e809f99',
            'loc': {'production_loc': 112638, 'total_loc': 154405},
            'binary': {'size_bytes': 2940336},
            'startup': {'median_ms': 4.47, 'peak_rss_mib': 7.50},
            'tests': {'test_cases_total': 312, 'assertions_total': 5421},
            'benchmarks': {
                'json_parse_write': {'median_value': 2.28, 'unit': 'us/op'},
                'settings_load': {'median_value': 42.73, 'unit': 'us/op'},
                'sse_parse_8k': {'median_value': 60.83, 'unit': 'us/op'},
                'jsonl_session_roundtrip_15_turns': {'median_value': 5.93, 'unit': 'ms/op'},
                'bash_output_spill_1_5m': {'median_value': 40.18, 'unit': 'ms/op'},
                'tui_session_frames': {'median_value': 21.23, 'unit': 'ms/op'},
            },
        }
        row = bench.format_markdown_row(report, 'Baseline (e809f99)')
        self.assertTrue(row.startswith('| Baseline (e809f99) |'))
        self.assertIn('112,638', row)
        self.assertIn('154,405', row)
        self.assertIn('2,940,336', row)
        self.assertIn('4.47 ms', row)
        self.assertIn('7.50 MiB', row)
        self.assertIn('312 / 5,421', row)
        self.assertIn('2.28 us', row)
        self.assertIn('21.23 ms', row)

    def test_format_baseline_diff_flags_regressions_and_improvements(self):
        base = {
            'git_sha': 'e809f99',
            'loc': {'production_loc': 100000, 'total_loc': 150000},
            'binary': {'size_bytes': 2940000},
            'startup': {'median_ms': 4.00, 'peak_rss_mib': 8.80},
            'tests': {'test_cases_total': 300, 'assertions_total': 50000},
            'benchmarks': {
                name: {'median_value': 10.0, 'unit': 'ms/op'}
                for name in bench.REQUIRED_BENCHMARKS
            },
        }
        cur = {
            'git_sha': '9405cf5',
            'loc': {'production_loc': 80000, 'total_loc': 110000},
            'binary': {'size_bytes': 3080000},
            'startup': {'median_ms': 3.80, 'peak_rss_mib': 8.50},
            'tests': {'test_cases_total': 114, 'assertions_total': 49000},
            'benchmarks': {
                name: {'median_value': 8.0 if name != 'sse_parse_8k' else 11.5, 'unit': 'ms/op'}
                for name in bench.REQUIRED_BENCHMARKS
            },
        }
        diff = bench.format_baseline_diff(cur, base)
        self.assertIn('Baseline Comparison (e809f99 -> 9405cf5):', diff)
        self.assertIn('prod_loc:        100,000 -> 80,000 (-20,000, -20.0%) [OK]', diff)
        self.assertIn('release_bytes:   2,940,000 B -> 3,080,000 B (+140,000, +4.8%) [REGR]', diff)
        self.assertIn('assertions:      50,000 -> 49,000 (-1,000, -2.0%) [REGR]', diff)
        self.assertIn('sse_parse_8k                       10.00 ms -> 11.50 ms (+1.50, +15.0%) [REGR]', diff)
        self.assertIn('bash_output_spill_1_5m             10.00 ms -> 8.00 ms (-2.00, -20.0%) [OK]', diff)


if __name__ == '__main__':
    unittest.main()
