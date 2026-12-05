#!/usr/bin/env python3
"""On-demand offline benchmark and codebase-metrics harness for Pike (Spec #93).

Measures deterministically with zero network access:
  - Dual-metric repository LOC (production = src/ + include/, and total repo LOC)
  - Stripped Release `pike` binary size
  - `pike --version` cold startup median latency and native Linux child peak RSS (`wait4`)
  - `pike_tests` test case and assertion counts
  - All six offline hot-path microbenchmarks from `pike_bench`
"""
import argparse
import datetime
import json
import os
import pathlib
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent

CODE_SUFFIXES = frozenset({'.cpp', '.hpp', '.c', '.h'})
EXCLUDED_TEST_DIRS = frozenset({'fixtures'})

REQUIRED_BENCHMARKS = (
    'json_parse_write',
    'settings_load',
    'sse_parse_8k',
    'jsonl_session_roundtrip_15_turns',
    'bash_output_spill_1_5m',
    'tui_session_frames',
)

_DOCTEST_CASES_RE = re.compile(
    r'^\[doctest\]\s+test cases:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed',
    re.MULTILINE,
)
_DOCTEST_ASSERTS_RE = re.compile(
    r'^\[doctest\]\s+assertions:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed',
    re.MULTILINE,
)


def _count_files(paths) -> tuple[int, int]:
    files = sorted({p for p in paths if p.is_file()})
    total_lines = 0
    for path in files:
        total_lines += len(path.read_text(encoding='utf-8').splitlines())
    return len(files), total_lines


def count_repo_loc(root: pathlib.Path = REPO_ROOT) -> dict:
    """Count dual-metric LOC (production vs full repository) deterministically."""
    src_dir = root / 'src'
    inc_dir = root / 'include'
    tests_dir = root / 'tests'
    scripts_dir = root / 'scripts'
    cmake_dir = root / 'cmake'

    src_files, src_loc = _count_files(
        p for p in (src_dir.rglob('*') if src_dir.is_dir() else ())
        if p.suffix in CODE_SUFFIXES
    )
    inc_files, inc_loc = _count_files(
        p for p in (inc_dir.rglob('*') if inc_dir.is_dir() else ())
        if p.suffix in CODE_SUFFIXES
    )
    test_files, test_loc = _count_files(
        p for p in (tests_dir.rglob('*') if tests_dir.is_dir() else ())
        if p.suffix in CODE_SUFFIXES
        and not any(part in EXCLUDED_TEST_DIRS for part in p.relative_to(tests_dir).parts)
    )
    scripts_cmake_paths: list[pathlib.Path] = []
    if scripts_dir.is_dir():
        scripts_cmake_paths.extend(scripts_dir.glob('*.py'))
        scripts_cmake_paths.extend(scripts_dir.glob('*.sh'))
    if cmake_dir.is_dir():
        scripts_cmake_paths.extend(cmake_dir.glob('*.cmake'))
    cmake_lists = root / 'CMakeLists.txt'
    if cmake_lists.is_file():
        scripts_cmake_paths.append(cmake_lists)
    scripts_cmake_files, scripts_cmake_loc = _count_files(scripts_cmake_paths)

    production_files = src_files + inc_files
    production_loc = src_loc + inc_loc
    total_files = production_files + test_files + scripts_cmake_files
    total_loc = production_loc + test_loc + scripts_cmake_loc

    return {
        'src_files': src_files,
        'src_loc': src_loc,
        'include_files': inc_files,
        'include_loc': inc_loc,
        'production_files': production_files,
        'production_loc': production_loc,
        'tests_files': test_files,
        'tests_loc': test_loc,
        'scripts_cmake_files': scripts_cmake_files,
        'scripts_cmake_loc': scripts_cmake_loc,
        'total_files': total_files,
        'total_loc': total_loc,
    }


def parse_doctest_summary(output: str) -> dict | None:
    """Extract doctest test case and assertion counts from stdout/stderr text."""
    cases_matches = list(_DOCTEST_CASES_RE.finditer(output))
    asserts_matches = list(_DOCTEST_ASSERTS_RE.finditer(output))
    if not cases_matches or not asserts_matches:
        return None
    cm = cases_matches[-1]
    am = asserts_matches[-1]
    return {
        'test_cases_total': int(cm.group(1)),
        'test_cases_passed': int(cm.group(2)),
        'test_cases_failed': int(cm.group(3)),
        'assertions_total': int(am.group(1)),
        'assertions_passed': int(am.group(2)),
        'assertions_failed': int(am.group(3)),
    }


def run_with_wait4(
    cmd: list[str],
    *,
    cwd: pathlib.Path | str | None = None,
    env: dict[str, str] | None = None,
    capture_output: bool = True,
) -> dict:
    """Run a child process and reap it with Linux wait4() to obtain exact ru_maxrss."""
    if capture_output:
        fout = tempfile.TemporaryFile()
        ferr = tempfile.TemporaryFile()
    else:
        fout = subprocess.DEVNULL
        ferr = subprocess.DEVNULL

    try:
        t0 = time.perf_counter()
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            env=env,
            stdout=fout,
            stderr=ferr,
        )
        _, status, rusage = os.wait4(proc.pid, 0)
        wall_ms = (time.perf_counter() - t0) * 1000.0
        exit_code = os.waitstatus_to_exitcode(status)
        proc.returncode = exit_code

        stdout_text = ''
        stderr_text = ''
        if capture_output:
            fout.seek(0)
            ferr.seek(0)
            stdout_text = fout.read().decode('utf-8', errors='replace')
            stderr_text = ferr.read().decode('utf-8', errors='replace')
    finally:
        if capture_output:
            fout.close()
            ferr.close()

    # On Linux, wait4() rusage.ru_maxrss is reported in KiB.
    peak_rss_kb = int(rusage.ru_maxrss)
    return {
        'exit_code': exit_code,
        'wall_ms': wall_ms,
        'cpu_user_ms': rusage.ru_utime * 1000.0,
        'cpu_sys_ms': rusage.ru_stime * 1000.0,
        'peak_rss_kb': peak_rss_kb,
        'peak_rss_mib': round(peak_rss_kb / 1024.0, 2),
        'stdout': stdout_text,
        'stderr': stderr_text,
    }


_STARTUP_PROBE_C = r'''
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc < 4) {
    return 2;
  }
  int warmup = atoi(argv[1]);
  int runs = atoi(argv[2]);
  int devnull = open("/dev/null", O_WRONLY);
  for (int i = 0; i < warmup + runs; ++i) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = fork();
    if (pid < 0) {
      return 3;
    }
    if (pid == 0) {
      if (devnull >= 0) {
        dup2(devnull, 1);
        dup2(devnull, 2);
        close(devnull);
      }
      execvp(argv[3], argv + 3);
      _exit(127);
    }
    int status = 0;
    struct rusage ru;
    if (wait4(pid, &status, 0, &ru) < 0) {
      return 4;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      return 5;
    }
    if (i >= warmup) {
      double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                  (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
      printf("%.4f %ld\n", ms, ru.ru_maxrss);
    }
  }
  if (devnull >= 0) {
    close(devnull);
  }
  return 0;
}
'''


def _find_c_compiler() -> str | None:
    for candidate in ('clang', 'gcc', 'cc'):
        found = shutil.which(candidate)
        if found:
            return found
    return None


def _measure_startup_native(
    cmd: list[str],
    *,
    runs: int,
    warmup: int,
    cwd: pathlib.Path | str | None,
) -> tuple[list[float], list[int]] | None:
    """Measure child startup latency & true ru_maxrss from a tiny native C parent.

    On Linux, `fork()` initializes the child's `signal->maxrss` from the parent's
    current RSS; spawning a small binary (~8 MiB) from Python (~19 MiB) masks the
    child's real peak RSS. Compiling a tiny ~1.8 MiB C wait4 reaper eliminates
    parent-RSS contamination while measuring genuine kernel `ru_maxrss`.
    """
    cc = _find_c_compiler()
    if cc is None:
        return None
    with tempfile.TemporaryDirectory(prefix='pike-rss-probe-') as tmp:
        src = pathlib.Path(tmp) / 'probe.c'
        exe = pathlib.Path(tmp) / 'probe'
        src.write_text(_STARTUP_PROBE_C, encoding='utf-8')
        comp = subprocess.run([cc, '-O2', str(src), '-o', str(exe)], capture_output=True, text=True)
        if comp.returncode != 0:
            return None
        proc = subprocess.run(
            [str(exe), str(warmup), str(runs), *cmd],
            cwd=cwd,
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f'startup probe failed (exit={proc.returncode}): {" ".join(cmd)}'
            )
        wall_ms: list[float] = []
        rss_kb: list[int] = []
        for line in proc.stdout.splitlines():
            parts = line.split()
            if len(parts) == 2:
                wall_ms.append(float(parts[0]))
                rss_kb.append(int(parts[1]))
        if len(wall_ms) != runs:
            raise RuntimeError(f'startup probe returned {len(wall_ms)} samples (expected {runs})')
        return wall_ms, rss_kb


def measure_startup(
    cmd: list[str],
    *,
    runs: int = 25,
    warmup: int = 3,
    cwd: pathlib.Path | str | None = None,
) -> dict:
    """Measure cold startup latency and native Linux child peak RSS across runs."""
    native = _measure_startup_native(cmd, runs=runs, warmup=warmup, cwd=cwd)
    if native is not None:
        wall_samples_ms, rss_samples_kb = native
        rss_source = 'native_wait4'
    else:
        for _ in range(warmup):
            res = run_with_wait4(cmd, cwd=cwd, capture_output=False)
            if res['exit_code'] != 0:
                raise RuntimeError(
                    f'startup warmup failed (exit={res["exit_code"]}): {" ".join(cmd)}'
                )

        wall_samples_ms = []
        rss_samples_kb = []
        for _ in range(runs):
            res = run_with_wait4(cmd, cwd=cwd, capture_output=False)
            if res['exit_code'] != 0:
                raise RuntimeError(
                    f'startup run failed (exit={res["exit_code"]}): {" ".join(cmd)}'
                )
            wall_samples_ms.append(res['wall_ms'])
            rss_samples_kb.append(res['peak_rss_kb'])
        rss_source = 'python_wait4'

    peak_rss_kb = max(rss_samples_kb)
    median_rss_kb = int(statistics.median(rss_samples_kb))
    return {
        'runs': runs,
        'warmup': warmup,
        'rss_source': rss_source,
        'median_ms': round(statistics.median(wall_samples_ms), 3),
        'mean_ms': round(statistics.mean(wall_samples_ms), 3),
        'min_ms': round(min(wall_samples_ms), 3),
        'max_ms': round(max(wall_samples_ms), 3),
        'median_rss_kb': median_rss_kb,
        'median_rss_mib': round(median_rss_kb / 1024.0, 2),
        'peak_rss_kb': peak_rss_kb,
        'peak_rss_mib': round(peak_rss_kb / 1024.0, 2),
    }


def parse_pike_bench_json(raw: str) -> dict[str, dict]:
    """Parse `pike_bench --json` output and ensure all six hot paths are present."""
    payload = json.loads(raw)
    entries = payload.get('benchmarks')
    if not isinstance(entries, list):
        raise ValueError('pike_bench JSON missing "benchmarks" array')

    by_name: dict[str, dict] = {}
    for entry in entries:
        if not isinstance(entry, dict) or 'name' not in entry:
            continue
        by_name[str(entry['name'])] = entry

    missing = [name for name in REQUIRED_BENCHMARKS if name not in by_name]
    if missing:
        raise ValueError(f'pike_bench JSON missing required benchmarks: {", ".join(missing)}')
    return by_name


def _run_checked(cmd: list[str], *, cwd: pathlib.Path, env: dict[str, str] | None = None) -> None:
    proc = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if proc.returncode != 0:
        if proc.stdout:
            print(proc.stdout, end='', file=sys.stderr)
        if proc.stderr:
            print(proc.stderr, end='', file=sys.stderr)
        raise RuntimeError(f'command failed (exit={proc.returncode}): {" ".join(cmd)}')


def ensure_release_targets(repo_root: pathlib.Path, release_dir: pathlib.Path, jobs: int) -> None:
    env = os.environ | {'CMAKE_BUILD_PARALLEL_LEVEL': str(jobs)}
    if not (release_dir / 'build.ninja').is_file():
        if release_dir == repo_root / 'build' / 'release':
            _run_checked(['cmake', '--preset', 'release'], cwd=repo_root, env=env)
        else:
            _run_checked(
                [
                    'cmake', '-S', str(repo_root), '-B', str(release_dir),
                    '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                    '-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++',
                ],
                cwd=repo_root,
                env=env,
            )
    _run_checked(
        ['cmake', '--build', str(release_dir), '--target', 'pike', 'pike_bench'],
        cwd=repo_root,
        env=env,
    )


def ensure_dev_tests(repo_root: pathlib.Path, dev_dir: pathlib.Path, jobs: int) -> None:
    env = os.environ | {'CMAKE_BUILD_PARALLEL_LEVEL': str(jobs)}
    if not (dev_dir / 'build.ninja').is_file():
        if dev_dir == repo_root / 'build' / 'dev':
            _run_checked(['cmake', '--preset', 'dev'], cwd=repo_root, env=env)
        else:
            _run_checked(
                [
                    'cmake', '-S', str(repo_root), '-B', str(dev_dir),
                    '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Debug',
                    '-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++',
                ],
                cwd=repo_root,
                env=env,
            )
    _run_checked(
        [
            'cmake', '--build', str(dev_dir), '--target',
            'pike_tests', 'pike', 'pike_fake_mcp_server', 'pike_fake_mcp_http_server',
        ],
        cwd=repo_root,
        env=env,
    )


def git_short_sha(repo_root: pathlib.Path) -> str:
    res = subprocess.run(
        ['git', '-C', str(repo_root), 'rev-parse', '--short', 'HEAD'],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else 'unknown'


def _fmt_bench_cell(entry: dict) -> str:
    val = float(entry['median_value'])
    unit_short = 'ms' if entry.get('unit') == 'ms/op' else 'us'
    return f'{val:.2f} {unit_short}'


def format_markdown_row(report: dict, label: str) -> str:
    loc = report['loc']
    size_bytes = report['binary']['size_bytes']
    startup = report['startup']
    tests = report.get('tests')
    benches = report['benchmarks']

    tests_cell = (
        f"{tests['test_cases_total']:,} / {tests['assertions_total']:,}"
        if tests is not None
        else 'skipped'
    )
    cells = [
        label,
        f"`{report['git_sha']}`",
        f"{loc['production_loc']:,}",
        f"{loc['total_loc']:,}",
        f"{size_bytes:,} B ({size_bytes / (1024 * 1024):.2f} MiB)",
        f"{startup['median_ms']:.2f} ms",
        f"{startup['peak_rss_mib']:.2f} MiB",
        tests_cell,
        _fmt_bench_cell(benches['json_parse_write']),
        _fmt_bench_cell(benches['settings_load']),
        _fmt_bench_cell(benches['sse_parse_8k']),
        _fmt_bench_cell(benches['jsonl_session_roundtrip_15_turns']),
        _fmt_bench_cell(benches['bash_output_spill_1_5m']),
        _fmt_bench_cell(benches['tui_session_frames']),
    ]
    return '| ' + ' | '.join(cells) + ' |'


def _fmt_delta(cur: float, base: float, unit: str = '', lower_is_better: bool = True,
               decimals: int = 2) -> str:
    diff = cur - base
    pct = (diff / base * 100.0) if base else 0.0
    regressed = (diff > 0.0) if lower_is_better else (diff < 0.0)
    tag = 'REGR' if regressed and abs(pct) >= 1.0 else 'OK'
    suffix = f' {unit}' if unit else ''
    if decimals == 0:
        return f'{int(round(base)):,}{suffix} -> {int(round(cur)):,}{suffix} ({int(round(diff)):+,}, {pct:+.1f}%) [{tag}]'
    return f'{base:.{decimals}f}{suffix} -> {cur:.{decimals}f}{suffix} ({diff:+.{decimals}f}, {pct:+.1f}%) [{tag}]'


def format_baseline_diff(report: dict, baseline: dict) -> str:
    lines = [f"Baseline Comparison ({baseline.get('git_sha', '?')} -> {report.get('git_sha', '?')}):"]
    loc, b_loc = report['loc'], baseline['loc']
    lines.append(f"  prod_loc:        {_fmt_delta(loc['production_loc'], b_loc['production_loc'], decimals=0)}")
    lines.append(f"  total_loc:       {_fmt_delta(loc['total_loc'], b_loc['total_loc'], decimals=0)}")
    lines.append(f"  release_bytes:   {_fmt_delta(report['binary']['size_bytes'], baseline['binary']['size_bytes'], 'B', decimals=0)}")
    lines.append(f"  startup_ms:      {_fmt_delta(report['startup']['median_ms'], baseline['startup']['median_ms'], 'ms')}")
    lines.append(f"  peak_rss_mib:    {_fmt_delta(report['startup']['peak_rss_mib'], baseline['startup']['peak_rss_mib'], 'MiB')}")
    if report.get('tests') and baseline.get('tests'):
        lines.append(
            f"  assertions:      {_fmt_delta(report['tests']['assertions_total'], baseline['tests']['assertions_total'], lower_is_better=False, decimals=0)}"
        )
    for name in REQUIRED_BENCHMARKS:
        cur = report['benchmarks'][name]
        base = baseline['benchmarks'][name]
        unit = cur['unit'].removesuffix('/op')
        lines.append(f"  {name:34s} {_fmt_delta(float(cur['median_value']), float(base['median_value']), unit)}")
    return '\n'.join(lines)


def print_human_summary(report: dict) -> None:
    loc = report['loc']
    binary = report['binary']
    startup = report['startup']
    tests = report.get('tests')
    bench_proc = report['bench_process']
    benches = report['benchmarks']

    print(f"Pike Offline Benchmark Report (commit {report['git_sha']})")
    print(
        f"  LOC:            production={loc['production_loc']:,} "
        f"(src={loc['src_loc']:,}/{loc['src_files']}f, include={loc['include_loc']:,}/{loc['include_files']}f) | "
        f"tests={loc['tests_loc']:,}/{loc['tests_files']}f | "
        f"scripts+cmake={loc['scripts_cmake_loc']:,}/{loc['scripts_cmake_files']}f | "
        f"total={loc['total_loc']:,}"
    )
    print(f"  Release binary: {binary['size_bytes']:,} bytes ({binary['size_mib']:.2f} MiB) [{binary['path']}]")
    print(
        f"  Cold startup:   median={startup['median_ms']:.2f} ms "
        f"(min={startup['min_ms']:.2f}, max={startup['max_ms']:.2f}, n={startup['runs']}) | "
        f"peak_rss={startup['peak_rss_mib']:.2f} MiB ({startup['peak_rss_kb']} KiB)"
    )
    print(
        f"  Bench process:  wall={bench_proc['wall_ms']:.1f} ms | "
        f"peak_rss={bench_proc['peak_rss_mib']:.2f} MiB ({bench_proc['peak_rss_kb']} KiB)"
    )
    if tests is not None:
        print(
            f"  pike_tests:     {tests['test_cases_passed']}/{tests['test_cases_total']} test cases, "
            f"{tests['assertions_passed']}/{tests['assertions_total']} assertions"
        )
    print('  Hot-path microbenchmarks:')
    for name in REQUIRED_BENCHMARKS:
        entry = benches[name]
        val = float(entry['median_value'])
        unit = entry['unit']
        extra = ''
        if entry.get('throughput_mib_s', 0.0) > 0.0:
            extra = f" ({entry['throughput_mib_s']:.1f} MiB/s)"
        print(f"    {name:34s} {val:8.2f} {unit}{extra}")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    default_jobs = int(os.environ.get('CMAKE_BUILD_PARALLEL_LEVEL', '4') or '4')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '--release-dir',
        default=str(REPO_ROOT / 'build' / 'release'),
        help='Release CMake build directory (default: build/release)',
    )
    parser.add_argument(
        '--dev-dir',
        default=str(REPO_ROOT / 'build' / 'dev'),
        help='Debug CMake build directory containing pike_tests (default: build/dev)',
    )
    parser.add_argument(
        '--no-build',
        action='store_true',
        help='Skip CMake configure/build steps and use existing binaries',
    )
    parser.add_argument(
        '--skip-tests',
        action='store_true',
        help='Skip running pike_tests for test case and assertion counts',
    )
    parser.add_argument(
        '-j', '--jobs',
        type=int,
        default=default_jobs,
        help='Parallel build jobs (default: CMAKE_BUILD_PARALLEL_LEVEL or 4)',
    )
    parser.add_argument(
        '--startup-runs',
        type=int,
        default=25,
        help='Number of measured `pike --version` startup runs (default: 25)',
    )
    parser.add_argument(
        '--startup-warmup',
        type=int,
        default=3,
        help='Number of warmup `pike --version` runs (default: 3)',
    )
    parser.add_argument(
        '--quick',
        action='store_true',
        help='Run pike_bench with reduced iteration counts for quick smoke checks',
    )
    parser.add_argument(
        '--json',
        action='store_true',
        help='Emit the full structured JSON report to stdout',
    )
    parser.add_argument(
        '--json-out',
        metavar='PATH',
        help='Write the full structured JSON report to PATH',
    )
    parser.add_argument(
        '--markdown-row',
        metavar='LABEL',
        help='Print a Markdown progress-table row with the given milestone label',
    )
    parser.add_argument(
        '--baseline',
        metavar='PATH',
        help='Compare against a previously saved --json-out baseline report',
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    release_dir = pathlib.Path(args.release_dir).resolve()
    dev_dir = pathlib.Path(args.dev_dir).resolve()

    if not args.no_build:
        ensure_release_targets(REPO_ROOT, release_dir, args.jobs)
        if not args.skip_tests:
            ensure_dev_tests(REPO_ROOT, dev_dir, args.jobs)

    pike_bin = release_dir / 'pike'
    bench_bin = release_dir / 'pike_bench'
    if not pike_bin.is_file():
        print(f'FAIL: Release pike binary not found at {pike_bin}', file=sys.stderr)
        return 1
    if not bench_bin.is_file():
        print(f'FAIL: Release pike_bench binary not found at {bench_bin}', file=sys.stderr)
        return 1

    loc = count_repo_loc(REPO_ROOT)
    size_bytes = pike_bin.stat().st_size

    startup = measure_startup(
        [str(pike_bin), '--version'],
        runs=args.startup_runs,
        warmup=args.startup_warmup,
        cwd=REPO_ROOT,
    )

    bench_cmd = [str(bench_bin), '--json']
    if args.quick:
        bench_cmd.append('--quick')
    bench_run = run_with_wait4(bench_cmd, cwd=REPO_ROOT, capture_output=True)
    if bench_run['exit_code'] != 0:
        if bench_run['stderr']:
            print(bench_run['stderr'], end='', file=sys.stderr)
        print(f"FAIL: pike_bench exited with code {bench_run['exit_code']}", file=sys.stderr)
        return 1
    benchmarks = parse_pike_bench_json(bench_run['stdout'])
    bench_payload = json.loads(bench_run['stdout'])
    bench_self_rss_kb = int(bench_payload.get('peak_rss_kb') or 0)
    bench_peak_rss_kb = bench_self_rss_kb if bench_self_rss_kb > 0 else bench_run['peak_rss_kb']

    tests_summary = None
    if not args.skip_tests:
        test_bin = dev_dir / 'pike_tests'
        if not test_bin.is_file():
            print(f'FAIL: pike_tests binary not found at {test_bin}', file=sys.stderr)
            return 1
        test_run = run_with_wait4([str(test_bin)], cwd=REPO_ROOT, capture_output=True)
        if test_run['exit_code'] != 0:
            if test_run['stdout']:
                print(test_run['stdout'], end='', file=sys.stderr)
            if test_run['stderr']:
                print(test_run['stderr'], end='', file=sys.stderr)
            print(f"FAIL: pike_tests exited with code {test_run['exit_code']}", file=sys.stderr)
            return 1
        tests_summary = parse_doctest_summary(test_run['stdout'] + '\n' + test_run['stderr'])
        if tests_summary is None:
            print('FAIL: unable to parse doctest summary from pike_tests output', file=sys.stderr)
            return 1

    report = {
        'timestamp_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(timespec='seconds'),
        'git_sha': git_short_sha(REPO_ROOT),
        'loc': loc,
        'binary': {
            'path': str(pike_bin),
            'size_bytes': size_bytes,
            'size_mib': round(size_bytes / (1024.0 * 1024.0), 2),
        },
        'startup': startup,
        'bench_process': {
            'wall_ms': round(bench_run['wall_ms'], 2),
            'cpu_user_ms': round(bench_run['cpu_user_ms'], 2),
            'cpu_sys_ms': round(bench_run['cpu_sys_ms'], 2),
            'peak_rss_kb': bench_peak_rss_kb,
            'peak_rss_mib': round(bench_peak_rss_kb / 1024.0, 2),
            'rss_source': 'proc_self_vmhwm' if bench_self_rss_kb > 0 else 'python_wait4',
        },
        'tests': tests_summary,
        'benchmarks': benchmarks,
    }

    if args.json_out:
        out_path = pathlib.Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')

    if args.json:
        print(json.dumps(report, indent=2))
    elif args.markdown_row:
        print(format_markdown_row(report, args.markdown_row))
    else:
        print_human_summary(report)
        if args.baseline:
            baseline = json.loads(pathlib.Path(args.baseline).read_text(encoding='utf-8'))
            print()
            print(format_baseline_diff(report, baseline))
    return 0


if __name__ == '__main__':
    sys.exit(main())
