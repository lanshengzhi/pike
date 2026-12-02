#!/usr/bin/env python3
"""Manual (non-CI) live-model benchmark and JSONL diagnostic harness for Pike.

Measures wall time, kernel-accounted CPU time (`wait4`), low-overhead `/proc`
host and process-tree RSS, turn/tool counts, nested-event leaks, and per-turn
KV-cache hit drops (`cacheRead` regressions). Supports optional `--compare-pi`
side-by-side runs and offline `--analyze <log.jsonl>` inspection.
"""
import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def read_rss_kb(pid: int, page_kb: int) -> int | None:
    try:
        raw = pathlib.Path(f'/proc/{pid}/statm').read_text(encoding='ascii')
        fields = raw.split()
        if len(fields) >= 2:
            return int(fields[1]) * page_kb
    except (OSError, ValueError):
        return None
    return None


def read_direct_children(pid: int) -> list[int]:
    children: list[int] = []
    task_dir = pathlib.Path(f'/proc/{pid}/task')
    try:
        entries = list(task_dir.iterdir())
    except OSError:
        return children
    for tid_dir in entries:
        try:
            raw = (tid_dir / 'children').read_text(encoding='ascii').strip()
        except OSError:
            continue
        if not raw:
            continue
        for tok in raw.split():
            if tok.isdigit():
                children.append(int(tok))
    return children


def sample_process_tree(root_pid: int, page_kb: int) -> tuple[int, int, int]:
    """Return (root_rss_kb, total_tree_rss_kb, proc_count) using O(descendants) /proc reads."""
    root_rss = read_rss_kb(root_pid, page_kb)
    if root_rss is None:
        return (0, 0, 0)

    seen = {root_pid}
    stack = read_direct_children(root_pid)
    total_rss = root_rss
    while stack:
        pid = stack.pop()
        if pid in seen:
            continue
        seen.add(pid)
        rss = read_rss_kb(pid, page_kb)
        if rss is not None:
            total_rss += rss
        for ch in read_direct_children(pid):
            if ch not in seen:
                stack.append(ch)
    return (root_rss, total_rss, len(seen))


def analyze_jsonl_lines(
    lines,
    *,
    cache_drop_ratio: float = 0.5,
    cache_drop_min_peak: int = 4096,
) -> dict:
    """Parse `--mode json` NDJSON lines into metrics and KV-cache drop diagnostics."""
    starts: list[str] = []
    assistant_tool_calls = 0
    assistant_turns = 0
    tool_updates = 0
    tool_errors = 0
    codemode_calls = 0
    codemode_nested_total = 0
    codemode_wall_ms = 0
    usage = {
        'input': 0,
        'output': 0,
        'cacheRead': 0,
        'cacheWrite': 0,
        'totalTokens': 0,
        'cost': 0.0,
    }
    prev_cache_read = 0
    cache_drops: list[dict] = []
    final_texts: list[str] = []

    for raw in lines:
        raw = raw.strip()
        if not raw or not raw.startswith('{'):
            continue
        try:
            ev = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ev_type = ev.get('type')
        if ev_type == 'tool_execution_start':
            name = ev.get('toolName') or ev.get('tool_name') or ''
            starts.append(name)
            if name == 'codemode':
                codemode_calls += 1
        elif ev_type == 'tool_execution_update':
            tool_updates += 1
        elif ev_type == 'tool_execution_end':
            name = ev.get('toolName') or ev.get('tool_name') or ''
            if ev.get('isError'):
                tool_errors += 1
            details = (ev.get('result') or {}).get('details') or {}
            if name == 'codemode' and isinstance(details, dict):
                if 'nested_calls_total' in details:
                    codemode_nested_total += int(details.get('nested_calls_total') or 0)
                elif isinstance(details.get('calls'), list):
                    codemode_nested_total += len(details['calls'])
                if 'wall_time_ms' in details:
                    codemode_wall_ms += int(details.get('wall_time_ms') or 0)
                elif 'durationMs' in details:
                    codemode_wall_ms += int(details.get('durationMs') or 0)
        elif ev_type == 'message_end':
            msg = ev.get('message') or {}
            if msg.get('role') != 'assistant':
                continue
            assistant_turns += 1
            content = msg.get('content') or []
            turn_texts = []
            for block in content:
                if not isinstance(block, dict):
                    continue
                btype = block.get('type')
                if btype == 'toolCall':
                    assistant_tool_calls += 1
                elif btype == 'text' and block.get('text'):
                    turn_texts.append(block['text'])
            if turn_texts:
                final_texts.append('\n'.join(turn_texts))

            u = msg.get('usage') or {}
            if isinstance(u, dict):
                turn_cache_read = int(u.get('cacheRead') or 0)
                usage['input'] += int(u.get('input') or 0)
                usage['output'] += int(u.get('output') or 0)
                usage['cacheRead'] += turn_cache_read
                usage['cacheWrite'] += int(u.get('cacheWrite') or 0)
                usage['totalTokens'] += int(u.get('totalTokens') or 0)
                cost = u.get('cost')
                if isinstance(cost, dict):
                    usage['cost'] += float(cost.get('total') or 0.0)
                elif isinstance(cost, (int, float)):
                    usage['cost'] += float(cost)
                if (
                    prev_cache_read >= cache_drop_min_peak
                    and turn_cache_read < int(prev_cache_read * cache_drop_ratio)
                ):
                    cache_drops.append({
                        'turn': assistant_turns,
                        'prev_cache_read': prev_cache_read,
                        'cache_read': turn_cache_read,
                    })
                prev_cache_read = turn_cache_read

    leaked_nested_starts = max(0, len(starts) - assistant_tool_calls)
    return {
        'assistant_turns': assistant_turns,
        'assistant_tool_calls': assistant_tool_calls,
        'tool_execution_starts': len(starts),
        'leaked_nested_starts': leaked_nested_starts,
        'tool_breakdown': {n: starts.count(n) for n in sorted(set(starts))},
        'tool_updates': tool_updates,
        'tool_errors': tool_errors,
        'codemode_calls': codemode_calls,
        'codemode_nested_total': codemode_nested_total,
        'codemode_wall_ms': codemode_wall_ms,
        'usage': usage,
        'cache_drops': cache_drops,
        'final_answer_chars': len(final_texts[-1]) if final_texts else 0,
    }


def run_profiled(
    label: str,
    cmd: list[str],
    cwd: str,
    out_dir: pathlib.Path,
    *,
    sample_ms: int = 50,
    cache_drop_ratio: float = 0.5,
) -> dict:
    stdout_path = out_dir / f'{label}.jsonl'
    stderr_path = out_dir / f'{label}.stderr'
    page_kb = os.sysconf('SC_PAGE_SIZE') // 1024
    sleep_s = max(0.01, sample_ms / 1000.0)

    t0 = time.monotonic()
    with open(stdout_path, 'wb') as fout, open(stderr_path, 'wb') as ferr:
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdout=fout,
            stderr=ferr,
            start_new_session=True,
        )
        root_peak_kb = 0
        tree_peak_kb = 0
        root_samples_kb: list[int] = []
        tree_samples_kb: list[int] = []
        max_procs = 0

        while True:
            root_kb, tree_kb, nprocs = sample_process_tree(proc.pid, page_kb)
            if nprocs > 0:
                root_peak_kb = max(root_peak_kb, root_kb)
                tree_peak_kb = max(tree_peak_kb, tree_kb)
                root_samples_kb.append(root_kb)
                tree_samples_kb.append(tree_kb)
                max_procs = max(max_procs, nprocs)

            pid_done, status, rusage = os.wait4(proc.pid, os.WNOHANG)
            if pid_done == proc.pid:
                break
            time.sleep(sleep_s)

    wall_s = time.monotonic() - t0
    exit_code = os.waitstatus_to_exitcode(status)
    cpu_user_ms = rusage.ru_utime * 1000.0
    cpu_sys_ms = rusage.ru_stime * 1000.0
    cpu_total_ms = cpu_user_ms + cpu_sys_ms

    with open(stdout_path, encoding='utf-8', errors='replace') as fin:
        parsed = analyze_jsonl_lines(fin, cache_drop_ratio=cache_drop_ratio)

    turns = max(1, parsed['assistant_turns'])
    result = {
        'label': label,
        'exit_code': exit_code,
        'wall_s': round(wall_s, 3),
        'cpu_user_ms': round(cpu_user_ms, 1),
        'cpu_sys_ms': round(cpu_sys_ms, 1),
        'cpu_total_ms': round(cpu_total_ms, 1),
        'cpu_per_turn_ms': round(cpu_total_ms / turns, 1),
        'kernel_maxrss_mib': round(rusage.ru_maxrss / 1024.0, 2),
        'root_peak_rss_mib': round(root_peak_kb / 1024.0, 2),
        'root_avg_rss_mib': round(
            (sum(root_samples_kb) / len(root_samples_kb) / 1024.0) if root_samples_kb else 0.0,
            2,
        ),
        'tree_peak_rss_mib': round(tree_peak_kb / 1024.0, 2),
        'max_procs': max_procs,
        'jsonl_path': str(stdout_path),
        **parsed,
    }
    (out_dir / f'{label}.summary.json').write_text(
        json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8'
    )
    return result


def default_pike_binary() -> str:
    rel = REPO_ROOT / 'build' / 'release' / 'pike'
    if rel.is_file():
        return str(rel)
    return str(REPO_ROOT / 'build' / 'dev' / 'pike')


def build_pike_cmd(args, prompt: str) -> list[str]:
    cmd = [
        args.pike,
        '-p',
        '--mode', 'json',
        '--no-session',
        '--no-mcp',
        '--no-skills',
        '--no-prompt-templates',
        '--no-themes',
    ]
    if args.provider:
        cmd.extend(['--provider', args.provider])
    cmd.extend(['--model', args.model, '--thinking', args.thinking, prompt])
    return cmd


def build_pi_cmd(args, prompt: str) -> list[str]:
    cmd = [
        args.pi_bin,
        '-p',
        '--mode', 'json',
        '--no-session',
        '--no-mcp',
        '--no-extensions',
        '-e', 'builtin:codemode',
        '--tools', '+codemode',
        '--no-skills',
        '--no-prompt-templates',
        '--no-themes',
    ]
    if args.provider:
        cmd.extend(['--provider', args.provider])
    cmd.extend(['--model', args.model, '--thinking', args.thinking, prompt])
    return cmd


def print_summary(result: dict) -> None:
    label = result.get('label', 'log')
    if 'wall_s' in result:
        print(
            f"{label:8s} | exit={result['exit_code']} | wall={result['wall_s']:6.2f}s | "
            f"cpu={result['cpu_total_ms']:7.1f}ms ({result['cpu_per_turn_ms']:.1f}ms/turn) | "
            f"root_rss={result['root_peak_rss_mib']:5.1f}MiB | tree_rss={result['tree_peak_rss_mib']:5.1f}MiB | "
            f"turns={result['assistant_turns']} | calls={result['assistant_tool_calls']} "
            f"(starts={result['tool_execution_starts']}, leaks={result['leaked_nested_starts']}) | "
            f"nested={result['codemode_nested_total']} | tokens={result['usage']['totalTokens']}"
        )
    else:
        print(
            f"{label:8s} | turns={result['assistant_turns']} | calls={result['assistant_tool_calls']} "
            f"(starts={result['tool_execution_starts']}, leaks={result['leaked_nested_starts']}) | "
            f"nested={result['codemode_nested_total']} | errors={result['tool_errors']} | "
            f"tokens={result['usage']['totalTokens']}"
        )
    for drop in result.get('cache_drops', []):
        print(
            f"  WARN CACHE_DROP [{label}] turn={drop['turn']}: "
            f"cacheRead fell {drop['prev_cache_read']} -> {drop['cache_read']}"
        )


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

    prompt = args.prompt
    if args.prompt_file:
        prompt = pathlib.Path(args.prompt_file).read_text(encoding='utf-8')
    if not args.model or not prompt:
        print('error: --model and (--prompt or --prompt-file) are required unless --analyze is set', file=sys.stderr)
        return 2

    out_dir = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(tempfile.mkdtemp(prefix='pike-bench-'))
    out_dir.mkdir(parents=True, exist_ok=True)
    results = [
        run_profiled('pike', build_pike_cmd(args, prompt), args.cwd, out_dir,
                     sample_ms=args.sample_ms, cache_drop_ratio=args.cache_drop_ratio),
    ]
    if args.compare_pi:
        results.append(
            run_profiled('pi', build_pi_cmd(args, prompt), args.cwd, out_dir,
                         sample_ms=args.sample_ms, cache_drop_ratio=args.cache_drop_ratio),
        )
    for res in results:
        print_summary(res)
    print(f'Artifacts: {out_dir}')
    return 0 if all(r['exit_code'] == 0 for r in results) else 1


if __name__ == '__main__':
    sys.exit(main())
