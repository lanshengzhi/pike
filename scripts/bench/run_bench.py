#!/usr/bin/env python3
"""Run repo performance suites and fail CI when baselines regress."""

from __future__ import annotations

import argparse
import json
import math
import os
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

try:
    from .common import PI_FLAVORS, REPO_ROOT, default_pi_bin, default_pi_repo, default_pike_bin
except ImportError:  # Direct execution: python3 scripts/bench/run_bench.py
    from common import PI_FLAVORS, REPO_ROOT, default_pi_bin, default_pi_repo, default_pike_bin

SUITES = ("offline", "tui", "jsonl", "daemon", "search", "codemode", "long", "host_features", "core", "tools", "coding", "all")


@dataclass(frozen=True)
class Regression:
    metric: str
    baseline: float
    current: float
    change_pct: float


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", choices=SUITES, required=True)
    parser.add_argument("--compare", metavar="BASELINE_JSON", help="Fail on metrics above the baseline threshold")
    parser.add_argument("--threshold-pct", type=float, default=10.0, help="Allowed relative regression (default: 10%%)")
    parser.add_argument("--threshold-abs", type=float, default=0.0, help="Minimum absolute regression allowance")
    parser.add_argument("--pike-bin", default=default_pike_bin())
    parser.add_argument("--pi-bin", default=default_pi_bin())
    parser.add_argument("--pi-repo", default=default_pi_repo(),
                        help="Local Pi source repo checkout (or PI_REPO)")
    parser.add_argument("--pi-flavor", choices=PI_FLAVORS, default=os.environ.get("PI_FLAVOR", "auto"),
                        help="Pi binary flavor when --pi-repo is set: auto, node, or bun")
    parser.add_argument("--work-repo", default=os.environ.get("PIKE_BENCH_WORK_REPO", str(REPO_ROOT)))
    parser.add_argument("--output-dir", default=os.environ.get("PIKE_BENCH_OUTPUT_DIR", str(REPO_ROOT / "build" / "bench")))
    parser.add_argument("harness_args", nargs=argparse.REMAINDER,
                        help="Arguments after -- are forwarded to each selected harness")
    args = parser.parse_args(argv)
    if args.harness_args and args.harness_args[0] == "--":
        args.harness_args = args.harness_args[1:]
    if args.threshold_pct < 0 or args.threshold_abs < 0:
        parser.error("thresholds must be non-negative")
    return args


def flatten_numbers(value: Any, prefix: str = "") -> dict[str, float]:
    """Flatten finite numeric leaves; booleans and metadata are not metrics."""
    if isinstance(value, dict):
        result: dict[str, float] = {}
        for key, child in value.items():
            path = f"{prefix}.{key}" if prefix else str(key)
            result.update(flatten_numbers(child, path))
        return result
    if isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value):
        return {prefix: float(value)}
    return {}


def compare_metrics(current: Any, baseline: Any, threshold_pct: float = 10.0,
                    threshold_abs: float = 0.0) -> tuple[int, list[Regression]]:
    """Compare shared baseline leaves. Every tracked metric is lower-is-better."""
    current_numbers = flatten_numbers(current)
    baseline_numbers = flatten_numbers(baseline)
    compared = 0
    regressions: list[Regression] = []
    for metric, old in baseline_numbers.items():
        if metric not in current_numbers:
            continue
        compared += 1
        new = current_numbers[metric]
        allowance = max(abs(old) * threshold_pct / 100.0, threshold_abs)
        if new > old + allowance:
            change_pct = ((new - old) / abs(old) * 100.0) if old != 0 else math.inf
            regressions.append(Regression(metric, old, new, change_pct))
    return compared, regressions


def format_comparison(compared: int, regressions: list[Regression]) -> str:
    lines = [f"Baseline comparison: {compared} metric(s), {len(regressions)} regression(s)."]
    for item in regressions:
        pct = "inf" if math.isinf(item.change_pct) else f"{item.change_pct:.1f}%"
        lines.append(f"REGRESSION {item.metric}: {item.baseline:g} -> {item.current:g} ({pct})")
    return "\n".join(lines)


def suite_command(suite: str, args: argparse.Namespace, output_dir: Path) -> tuple[list[str], Path]:
    summary_path = output_dir / "summary.json"
    common = ["--pike-bin", args.pike_bin, "--pi-bin", args.pi_bin,
              "--output-dir", str(output_dir)]
    if getattr(args, "pi_repo", None):
        common.extend(["--pi-repo", args.pi_repo, "--pi-flavor", getattr(args, "pi_flavor", "auto")])
    if suite == "offline":
        command = [sys.executable, str(REPO_ROOT / "scripts" / "bench_offline.py"),
                   "--release-dir", str(Path(args.pike_bin).expanduser().resolve().parent),
                   "--json-out", str(summary_path)]
    else:
        script = {"tui": "bench_tui.py", "jsonl": "bench_jsonl.py",
                  "daemon": "bench_daemon.py", "search": "bench_search.py",
                  "codemode": "bench_codemode.py",
                  "long": "bench_long_session.py",
                  "host_features": "bench_host_features.py",
                  "core": "bench_core.py", "tools": "bench_tools.py",
                  "coding": "bench_coding.py"}[suite]
        command = [sys.executable, str(REPO_ROOT / "scripts" / "bench" / script), *common]
        if suite in ("core", "tools", "coding"):
            command.extend(["--work-repo", args.work_repo])
    command.extend(args.harness_args)
    return command, summary_path


def has_invalid_runs(value: Any) -> bool:
    """True when a harness reported at least one failed profile run."""
    if isinstance(value, dict):
        if value.get("all_ok") is False:
            return True
        return any(has_invalid_runs(child) for child in value.values())
    if isinstance(value, list):
        return any(has_invalid_runs(child) for child in value)
    return False


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    output_root = Path(args.output_dir).expanduser().resolve()
    suites = SUITES[:-1] if args.suite == "all" else (args.suite,)
    results: dict[str, Any] = {}
    for suite in suites:
        output_dir = output_root / suite
        output_dir.mkdir(parents=True, exist_ok=True)
        command, summary_path = suite_command(suite, args, output_dir)
        print(f"[bench] Running {suite}: {' '.join(command)}", flush=True)
        completed = subprocess.run(command, cwd=REPO_ROOT)
        if completed.returncode != 0:
            return completed.returncode
        results[suite] = json.loads(summary_path.read_text(encoding="utf-8"))
        if has_invalid_runs(results[suite]):
            print(f"[bench] {suite}: at least one profile run failed; "
                  "refusing to compare incomplete results", file=sys.stderr)
            return 3

    if args.compare:
        baseline = json.loads(Path(args.compare).expanduser().read_text(encoding="utf-8"))
        compared, regressions = compare_metrics(results, baseline, args.threshold_pct, args.threshold_abs)
        print(format_comparison(compared, regressions))
        uncovered = [suite for suite in suites if suite not in baseline]
        if uncovered:
            print(f"NOTE: baseline has no metrics for: {', '.join(uncovered)}",
                  file=sys.stderr)
        if regressions:
            return 1
        if compared == 0:
            print("No shared baseline metrics were found.", file=sys.stderr)
            return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
