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
            # Simulates a leaked nested call emitted as a top-level start:
            {'type': 'tool_execution_start', 'toolName': 'bash'},
            {'type': 'tool_execution_update', 'toolName': 'codemode'},
            {
                'type': 'tool_execution_end',
                'toolName': 'codemode',
                'isError': False,
                'result': {'details': {'nested_calls_total': 3, 'wall_time_ms': 42}},
            },
            {
                'type': 'message_end',
                'message': {
                    'role': 'assistant',
                    'content': [{'type': 'toolCall', 'name': 'codemode'}],
                    'usage': {'input': 1000, 'output': 100, 'cacheRead': 20000, 'totalTokens': 21100},
                },
            },
            # Turn 2: KV cache busted (20000 -> 6000)
            {
                'type': 'message_end',
                'message': {
                    'role': 'assistant',
                    'content': [{'type': 'text', 'text': 'final summary'}],
                    'usage': {'input': 8000, 'output': 200, 'cacheRead': 6000, 'totalTokens': 14200},
                },
            },
        ]
        res = bench.analyze_jsonl_lines(json.dumps(e) for e in events)
        self.assertEqual(res['assistant_turns'], 2)
        self.assertEqual(res['assistant_tool_calls'], 1)
        self.assertEqual(res['tool_execution_starts'], 2)
        self.assertEqual(res['leaked_nested_starts'], 1)
        self.assertEqual(res['codemode_calls'], 1)
        self.assertEqual(res['codemode_nested_total'], 3)
        self.assertEqual(res['codemode_wall_ms'], 42)
        self.assertEqual(res['usage']['totalTokens'], 35300)
        self.assertEqual(res['final_answer_chars'], len('final summary'))
        self.assertEqual(len(res['cache_drops']), 1)
        self.assertEqual(res['cache_drops'][0]['turn'], 2)
        self.assertEqual(res['cache_drops'][0]['prev_cache_read'], 20000)
        self.assertEqual(res['cache_drops'][0]['cache_read'], 6000)

    def test_analyze_reports_zero_leaks_and_zero_drops_on_clean_stream(self):
        events = [
            {'type': 'tool_execution_start', 'toolName': 'codemode'},
            {
                'type': 'tool_execution_end',
                'toolName': 'codemode',
                'isError': False,
                'result': {'details': {'nested_calls_total': 5, 'wall_time_ms': 19}},
            },
            {
                'type': 'message_end',
                'message': {
                    'role': 'assistant',
                    'content': [{'type': 'toolCall', 'name': 'codemode'}],
                    'usage': {'input': 500, 'output': 50, 'cacheRead': 10000, 'totalTokens': 10550},
                },
            },
            {
                'type': 'message_end',
                'message': {
                    'role': 'assistant',
                    'content': [{'type': 'text', 'text': 'done'}],
                    'usage': {'input': 300, 'output': 40, 'cacheRead': 10400, 'totalTokens': 10740},
                },
            },
        ]
        res = bench.analyze_jsonl_lines(json.dumps(e) for e in events)
        self.assertEqual(res['leaked_nested_starts'], 0)
        self.assertEqual(res['cache_drops'], [])

    def test_sample_process_tree_measures_self(self):
        page_kb = os.sysconf('SC_PAGE_SIZE') // 1024
        root_kb, tree_kb, nprocs = bench.sample_process_tree(os.getpid(), page_kb)
        self.assertGreater(root_kb, 0)
        self.assertGreaterEqual(tree_kb, root_kb)
        self.assertGreaterEqual(nprocs, 1)


if __name__ == '__main__':
    unittest.main()
