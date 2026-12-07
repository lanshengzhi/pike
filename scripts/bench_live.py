#!/usr/bin/env python3
"""Manual (non-CI) live-model benchmark and JSONL diagnostic harness for Pike."""
import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time

from _common import ROOT as REPO_ROOT


def read_rss_kb(pid: int, page_kb: int) -> int | None:
    try:
        fields = pathlib.Path(f'/proc/{pid}/statm').read_text(encoding='ascii').split()
        return int(fields[1]) * page_kb if len(fields) >= 2 else None
    except (OSError, ValueError):
        return None


def read_direct_children(pid: int) -> list[int]:
    children: list[int] = []
    try:
        entries = list(pathlib.Path(f'/proc/{pid}/task').iterdir())
    except OSError:
        return children
    for tid_dir in entries:
        try:
            raw = (tid_dir / 'children').read_text(encoding='ascii').strip()
        except OSError:
            continue
        children.extend(int(tok) for tok in raw.split() if tok.isdigit())
    return children


def sample_process_tree(root_pid: int, page_kb: int) -> tuple[int, int, int]:
    """Return (root_rss_kb, total_tree_rss_kb, proc_count) via /proc."""
    root_rss = read_rss_kb(root_pid, page_kb)
    if root_rss is None:
        return (0, 0, 0)
    seen, stack, total_rss = {root_pid}, read_direct_children(root_pid), root_rss
    while stack:
        pid = stack.pop()
        if pid in seen:
            continue
        seen.add(pid)
        if (rss := read_rss_kb(pid, page_kb)) is not None:
            total_rss += rss
        stack.extend(ch for ch in read_direct_children(pid) if ch not in seen)
    return (root_rss, total_rss, len(seen))


def analyze_jsonl_lines(lines, *, cache_drop_ratio: float = 0.5, cache_drop_min_peak: int = 4096) -> dict:
    """Parse `--mode json` NDJSON lines into metrics and KV-cache drop diagnostics."""
    starts: list[str] = []
    counts = dict(assistant_turns=0, assistant_tool_calls=0, tool_updates=0, tool_errors=0,
                  codemode_calls=0, codemode_nested_total=0, codemode_wall_ms=0)
    usage = dict(input=0, output=0, cacheRead=0, cacheWrite=0, totalTokens=0, cost=0.0)
    prev_cache_read, cache_drops, final_texts = 0, [], []

    for raw in lines:
        raw = raw.strip()
        if not raw.startswith('{'):
            continue
        try:
            ev = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ev_type = ev.get('type')
        if ev_type == 'tool_execution_start':
            name = ev.get('toolName') or ev.get('tool_name') or ''
            starts.append(name)
            counts['codemode_calls'] += int(name == 'codemode')
        elif ev_type == 'tool_execution_update':
            counts['tool_updates'] += 1
        elif ev_type == 'tool_execution_end':
            name = ev.get('toolName') or ev.get('tool_name') or ''
            counts['tool_errors'] += int(bool(ev.get('isError')))
            details = (ev.get('result') or {}).get('details')
            if name == 'codemode' and isinstance(details, dict):
                if 'nested_calls_total' in details:
                    counts['codemode_nested_total'] += int(details.get('nested_calls_total') or 0)
                elif isinstance(details.get('calls'), list):
                    counts['codemode_nested_total'] += len(details['calls'])
                wall = details.get('wall_time_ms') if 'wall_time_ms' in details else details.get('durationMs')
                counts['codemode_wall_ms'] += int(wall or 0)
        elif ev_type == 'message_end':
            msg = ev.get('message') or {}
            if msg.get('role') != 'assistant':
                continue
            counts['assistant_turns'] += 1
            turn_texts = []
            for block in msg.get('content') or ():
                if not isinstance(block, dict):
                    continue
                if block.get('type') == 'toolCall':
                    counts['assistant_tool_calls'] += 1
                elif block.get('type') == 'text' and block.get('text'):
                    turn_texts.append(block['text'])
            if turn_texts:
                final_texts.append('\n'.join(turn_texts))
            if isinstance(u := msg.get('usage'), dict):
                for key in ('input', 'output', 'cacheRead', 'cacheWrite', 'totalTokens'):
                    usage[key] += int(u.get(key) or 0)
                cost = u.get('cost')
                usage['cost'] += float(cost.get('total') or 0.0) if isinstance(cost, dict) else (
                    float(cost) if isinstance(cost, (int, float)) else 0.0
                )
                turn_cache = int(u.get('cacheRead') or 0)
                if prev_cache_read >= cache_drop_min_peak and turn_cache < int(prev_cache_read * cache_drop_ratio):
                    cache_drops.append({'turn': counts['assistant_turns'],
                                        'prev_cache_read': prev_cache_read, 'cache_read': turn_cache})
                prev_cache_read = turn_cache

    return {
        **counts,
        'tool_execution_starts': len(starts),
        'leaked_nested_starts': max(0, len(starts) - counts['assistant_tool_calls']),
        'tool_breakdown': {n: starts.count(n) for n in sorted(set(starts))},
        'usage': usage,
        'cache_drops': cache_drops,
        'final_answer_chars': len(final_texts[-1]) if final_texts else 0,
    }


def run_profiled(label: str, cmd: list[str], cwd: str, out_dir: pathlib.Path,
                 *, sample_ms: int = 50, cache_drop_ratio: float = 0.5) -> dict:
    stdout_path, stderr_path = out_dir / f'{label}.jsonl', out_dir / f'{label}.stderr'
    page_kb, sleep_s, t0 = os.sysconf('SC_PAGE_SIZE') // 1024, max(0.01, sample_ms / 1000.0), time.monotonic()
    root_samples: list[int] = []
    tree_peak_kb = max_procs = 0

    with open(stdout_path, 'wb') as fout, open(stderr_path, 'wb') as ferr:
        proc = subprocess.Popen(cmd, cwd=cwd, stdout=fout, stderr=ferr, start_new_session=True)
        while True:
            root_kb, tree_kb, nprocs = sample_process_tree(proc.pid, page_kb)
            if nprocs > 0:
                root_samples.append(root_kb)
                tree_peak_kb, max_procs = max(tree_peak_kb, tree_kb), max(max_procs, nprocs)
            pid_done, status, rusage = os.wait4(proc.pid, os.WNOHANG)
            if pid_done == proc.pid:
                break
            time.sleep(sleep_s)

    wall_s = time.monotonic() - t0
    cpu_user_ms, cpu_sys_ms = rusage.ru_utime * 1000.0, rusage.ru_stime * 1000.0
    cpu_total_ms = cpu_user_ms + cpu_sys_ms
    with open(stdout_path, encoding='utf-8', errors='replace') as fin:
        parsed = analyze_jsonl_lines(fin, cache_drop_ratio=cache_drop_ratio)

    result = {
        'label': label, 'exit_code': os.waitstatus_to_exitcode(status),
        'wall_s': round(wall_s, 3), 'cpu_user_ms': round(cpu_user_ms, 1),
        'cpu_sys_ms': round(cpu_sys_ms, 1), 'cpu_total_ms': round(cpu_total_ms, 1),
        'cpu_per_turn_ms': round(cpu_total_ms / max(1, parsed['assistant_turns']), 1),
        'kernel_maxrss_mib': round(rusage.ru_maxrss / 1024.0, 2),
        'root_peak_rss_mib': round(max(root_samples, default=0) / 1024.0, 2),
        'root_avg_rss_mib': round((sum(root_samples) / len(root_samples) / 1024.0) if root_samples else 0.0, 2),
        'tree_peak_rss_mib': round(tree_peak_kb / 1024.0, 2),
        'max_procs': max_procs, 'jsonl_path': str(stdout_path), **parsed,
    }
    (out_dir / f'{label}.summary.json').write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return result


def default_pike_binary() -> str:
    rel = REPO_ROOT / 'build' / 'release' / 'pike'
    return str(rel if rel.is_file() else REPO_ROOT / 'build' / 'dev' / 'pike')


def _build_agent_cmd(binary: str, extra: list[str], args, prompt: str) -> list[str]:
    cmd = [binary, '-p', '--mode', 'json', '--no-session', '--no-mcp', *extra,
           '--no-skills', '--no-prompt-templates', '--no-themes']
    if args.provider:
        cmd.extend(['--provider', args.provider])
    return [*cmd, '--model', args.model, '--thinking', args.thinking, prompt]


def build_pike_cmd(args, prompt: str) -> list[str]:
    return _build_agent_cmd(args.pike, ['--tools', '+codemode'], args, prompt)


def build_pi_cmd(args, prompt: str) -> list[str]:
    return _build_agent_cmd(args.pi_bin, ['--no-extensions', '-e', 'builtin:codemode', '--tools', '+codemode'], args, prompt)


def print_summary(result: dict) -> None:
    label = result.get('label', 'log')
    parts = [f'{label:8s}']
    if 'wall_s' in result:
        parts.extend([
            f"exit={result['exit_code']}", f"wall={result['wall_s']:6.2f}s",
            f"cpu={result['cpu_total_ms']:7.1f}ms ({result['cpu_per_turn_ms']:.1f}ms/turn)",
            f"root_rss={result['root_peak_rss_mib']:5.1f}MiB", f"tree_rss={result['tree_peak_rss_mib']:5.1f}MiB",
        ])
    parts.extend([
        f"turns={result['assistant_turns']}",
        f"calls={result['assistant_tool_calls']} (starts={result['tool_execution_starts']}, leaks={result['leaked_nested_starts']})",
        f"nested={result['codemode_nested_total']}",
    ])
    if 'wall_s' not in result:
        parts.append(f"errors={result['tool_errors']}")
    parts.append(f"tokens={result['usage']['totalTokens']}")
    print(' | '.join(parts))
    for drop in result.get('cache_drops', []):
        print(f"  WARN CACHE_DROP [{label}] turn={drop['turn']}: cacheRead fell {drop['prev_cache_read']} -> {drop['cache_read']}")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--analyze', metavar='JSONL', help='Analyze an existing --mode json log offline')
    parser.add_argument('--pike', default=default_pike_binary(), help='Path to pike binary')
    parser.add_argument('--pi-bin', default='pi', help='Path to pi binary (for --compare-pi)')
    parser.add_argument('--compare-pi', action='store_true', help='Also run pi with builtin:codemode sequentially')
    parser.add_argument('--provider', help='Provider name (e.g. magpie)')
    parser.add_argument('--model', help='Model pattern (e.g. opencode-go/deepseek-v4.1-flash)')
    parser.add_argument('--thinking', default='high', help='Thinking level (default: high)')
    parser.add_argument('--cwd', default='.', help='Working directory for the benchmarked run')
    parser.add_argument('--prompt', help='Prompt text to run')
    parser.add_argument('--prompt-file', help='Read prompt text from file')
    parser.add_argument('--out-dir', help='Directory to save raw JSONL/stderr/summary artifacts')
    parser.add_argument('--sample-ms', type=int, default=50, help='RSS sampling interval in ms (default: 50)')
    parser.add_argument('--cache-drop-ratio', type=float, default=0.5, help='Alert when cacheRead falls below ratio of peak')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.analyze:
        path = pathlib.Path(args.analyze)
        with open(path, encoding='utf-8', errors='replace') as fin:
            res = analyze_jsonl_lines(fin, cache_drop_ratio=args.cache_drop_ratio)
        res['label'] = path.stem
        print_summary(res)
        return 0

    prompt = pathlib.Path(args.prompt_file).read_text(encoding='utf-8') if args.prompt_file else args.prompt
    if not args.model or not prompt:
        print('error: --model and (--prompt or --prompt-file) are required unless --analyze is set', file=sys.stderr)
        return 2

    out_dir = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(tempfile.mkdtemp(prefix='pike-bench-'))
    out_dir.mkdir(parents=True, exist_ok=True)
    runs = [('pike', build_pike_cmd(args, prompt))]
    if args.compare_pi:
        runs.append(('pi', build_pi_cmd(args, prompt)))
    results = [run_profiled(label, cmd, args.cwd, out_dir, sample_ms=args.sample_ms,
                            cache_drop_ratio=args.cache_drop_ratio) for label, cmd in runs]
    for res in results:
        print_summary(res)
    print(f'Artifacts: {out_dir}')
    return 0 if all(r['exit_code'] == 0 for r in results) else 1


if __name__ == '__main__':
    sys.exit(main())
