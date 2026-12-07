#!/usr/bin/env python3
"""Offline unit tests for scripts/bench_live.py."""
import json
import os
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import bench_live as bench  # noqa: E402


class BenchLiveTest(unittest.TestCase):
    def test_analyze_detects_nested_leaks_and_cache_drops(self):
        events = [
            {'type': 'tool_execution_start', 'toolName': 'codemode'},
            {'type': 'tool_execution_start', 'toolName': 'bash'},
            {'type': 'tool_execution_update', 'toolName': 'codemode'},
            {'type': 'tool_execution_end', 'toolName': 'codemode', 'isError': False,
             'result': {'details': {'nested_calls_total': 3, 'wall_time_ms': 42}}},
            {'type': 'message_end', 'message': {
                'role': 'assistant', 'content': [{'type': 'toolCall', 'name': 'codemode'}],
                'usage': {'input': 1000, 'output': 100, 'cacheRead': 20000, 'totalTokens': 21100},
            }},
            {'type': 'message_end', 'message': {
                'role': 'assistant', 'content': [{'type': 'text', 'text': 'final summary'}],
                'usage': {'input': 8000, 'output': 200, 'cacheRead': 6000, 'totalTokens': 14200},
            }},
        ]
        res = bench.analyze_jsonl_lines(json.dumps(e) for e in events)
        for key, expected in (
            ('assistant_turns', 2), ('assistant_tool_calls', 1), ('tool_execution_starts', 2),
            ('leaked_nested_starts', 1), ('codemode_calls', 1), ('codemode_nested_total', 3),
            ('codemode_wall_ms', 42), ('final_answer_chars', len('final summary')),
        ):
            self.assertEqual(res[key], expected)
        self.assertEqual(res['usage']['totalTokens'], 35300)
        self.assertEqual(res['cache_drops'], [{'turn': 2, 'prev_cache_read': 20000, 'cache_read': 6000}])

    def test_analyze_reports_zero_leaks_and_zero_drops_on_clean_stream(self):
        events = [
            {'type': 'tool_execution_start', 'toolName': 'codemode'},
            {'type': 'tool_execution_end', 'toolName': 'codemode', 'isError': False,
             'result': {'details': {'nested_calls_total': 5, 'wall_time_ms': 19}}},
            {'type': 'message_end', 'message': {
                'role': 'assistant', 'content': [{'type': 'toolCall', 'name': 'codemode'}],
                'usage': {'input': 500, 'output': 50, 'cacheRead': 10000, 'totalTokens': 10550},
            }},
            {'type': 'message_end', 'message': {
                'role': 'assistant', 'content': [{'type': 'text', 'text': 'done'}],
                'usage': {'input': 300, 'output': 40, 'cacheRead': 10400, 'totalTokens': 10740},
            }},
        ]
        res = bench.analyze_jsonl_lines(json.dumps(e) for e in events)
        self.assertEqual(res['leaked_nested_starts'], 0)
        self.assertEqual(res['cache_drops'], [])

    def test_sample_process_tree_measures_self(self):
        root_kb, tree_kb, nprocs = bench.sample_process_tree(os.getpid(), os.sysconf('SC_PAGE_SIZE') // 1024)
        self.assertGreater(root_kb, 0)
        self.assertGreaterEqual(tree_kb, root_kb)
        self.assertGreaterEqual(nprocs, 1)

    def test_build_pike_cmd_enables_codemode(self):
        args = bench.parse_args(['--model', 'demo/model', '--prompt', 'hello'])
        cmd = bench.build_pike_cmd(args, 'hello')
        idx = cmd.index('--tools')
        self.assertEqual(cmd[idx + 1], '+codemode')


if __name__ == '__main__':
    unittest.main()
