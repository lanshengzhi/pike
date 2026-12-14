#!/usr/bin/env python3
"""Offline 100-Turn Deterministic Long-Session KV-Cache & PSS Benchmark Harness.

Inspired by `harness-perf-benchmark` and prompt-caching economics benchmarks:
runs a deterministic N-turn (default 100) scripted tool-use session against a
local loopback Anthropic Messages SSE server for BOTH Pike (`--mode host`) and
Pi (`--mode rpc`).

Measures:
- KV-cache prefix monotonicity: exact SHA-256 stability of `system` and `tools`
  across all N+1 inference requests (`system_mutations == 0`, `tools_mutations == 0`).
- Memory growth curve: PSS/RSS at turn checkpoints (1, 25%, 50%, 75%, 100%) and
  total `pss_growth_mb` + `peak_pss_mb`.
- Harness CPU and latency: `self_cpu_ms`, `total_wall_ms`, `per_turn_ms_median`.
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import json
import os
import select
import shutil
import socketserver
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

try:
    from .bench_daemon import (
        build_anthropic_text_sse,
        make_clean_env,
        read_proc_pss_kb,
        write_provider_config,
    )
    from .bench_search import build_anthropic_tool_use_sse
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import (
        host_patch,
        interactive_headless_mode,
        is_host_snapshot_event,
        is_pike_profile,
        is_run_settled_event,
        make_init_request,
        make_prompt_request,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_long_session.py
    from bench_daemon import (
        build_anthropic_text_sse,
        make_clean_env,
        read_proc_pss_kb,
        write_provider_config,
    )
    from bench_search import build_anthropic_tool_use_sse
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import (
        host_patch,
        interactive_headless_mode,
        is_host_snapshot_event,
        is_pike_profile,
        is_run_settled_event,
        make_init_request,
        make_prompt_request,
    )

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "long"
TMP_ROOT: Path | None = None

CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])


def _read_proc_rss_kb(pid: int) -> int | None:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        return None
    return None


def _read_proc_cpu_ms(pid: int) -> float | None:
    try:
        with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as f:
            data = f.read()
        fields = data[data.rfind(")") + 2 :].split()
        return round(((int(fields[11]) + int(fields[12])) / CLK_TCK) * 1000.0, 1)
    except (OSError, IndexError, ValueError):
        return None


def _canonical_sha256(obj: Any) -> str:
    raw = json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def generate_long_session_workspace(root: Path, num_files: int = 100) -> Path:
    """Create deterministic ~1.5 KB files for a scripted N-turn read loop."""
    src_dir = root / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    for i in range(num_files):
        lines = [
            f"// Deterministic module {i:03d} for long-session benchmark",
            f"export const MODULE_ID_{i:03d} = {i};",
        ]
        for ln in range(24):
            lines.append(
                f"export function step_{i:03d}_{ln:02d}(x: number): number {{ return (x * {(i + 3) % 17} + {ln}) % 997; }}"
            )
        (src_dir / f"mod_{i:03d}.ts").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return root


class ScriptedLongSessionServer:
    """Loopback Anthropic Messages SSE server tracking prefix monotonicity across N tool turns."""

    def __init__(self, target_turns: int) -> None:
        self.target_turns = target_turns
        self._lock = threading.Lock()
        self.reset(target_turns)
        parent = self

        class _Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
            allow_reuse_address = True
            daemon_threads = True

        class _Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            disable_nagle_algorithm = True

            def log_message(self, fmt: str, *args: Any) -> None:
                pass

            def do_POST(self) -> None:
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw_body = self.rfile.read(length) if length > 0 else b"{}"
                try:
                    req_obj = json.loads(raw_body.decode("utf-8", errors="replace"))
                except json.JSONDecodeError:
                    req_obj = {}

                with parent._lock:
                    req_idx = parent.request_count
                    parent.request_count += 1
                    sys_hash = _canonical_sha256(req_obj.get("system"))
                    tools_hash = _canonical_sha256(req_obj.get("tools"))
                    if parent.first_system_hash is None:
                        parent.first_system_hash = sys_hash
                    elif sys_hash != parent.first_system_hash:
                        parent.system_mutations += 1
                    if parent.first_tools_hash is None:
                        parent.first_tools_hash = tools_hash
                    elif tools_hash != parent.first_tools_hash:
                        parent.tools_mutations += 1
                    parent.request_bytes.append(len(raw_body))

                    if req_idx < parent.target_turns:
                        file_idx = req_idx % 100
                        payload = build_anthropic_tool_use_sse(
                            f"tu_long_{req_idx:04d}",
                            "read",
                            {"path": f"src/mod_{file_idx:03d}.ts"},
                        )
                    else:
                        payload = build_anthropic_text_sse(f"long-session-complete:{parent.target_turns}")

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
                self.wfile.flush()

        self._httpd = _Server(("127.0.0.1", 0), _Handler)
        self.port = int(self._httpd.server_address[1])
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def reset(self, target_turns: int | None = None) -> None:
        with self._lock:
            if target_turns is not None:
                self.target_turns = target_turns
            self.request_count = 0
            self.first_system_hash: str | None = None
            self.first_tools_hash: str | None = None
            self.system_mutations = 0
            self.tools_mutations = 0
            self.request_bytes: list[int] = []

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "requests": self.request_count,
                "system_mutations": self.system_mutations,
                "tools_mutations": self.tools_mutations,
                "prefix_mutations": self.system_mutations + self.tools_mutations,
                "first_request_bytes": self.request_bytes[0] if self.request_bytes else 0,
                "final_request_bytes": self.request_bytes[-1] if self.request_bytes else 0,
            }

    def close(self) -> None:
        self._httpd.shutdown()
        self._httpd.server_close()
        self._thread.join(timeout=2.0)


def write_pi_loopback_models(pi_agent_dir: Path, base_url: str) -> None:
    pi_agent_dir.mkdir(parents=True, exist_ok=True)
    (pi_agent_dir / "models.json").write_text(
        json.dumps(
            {
                "providers": {
                    "localbench": {
                        "baseUrl": base_url,
                        "api": "anthropic-messages",
                        "apiKey": "bench-key",
                        "models": [
                            {
                                "id": "bench-model",
                                "name": "Bench Model",
                                "reasoning": False,
                                "input": ["text"],
                                "contextWindow": 1000000,
                                "maxTokens": 8192,
                            }
                        ],
                    }
                }
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )


def run_long_session_for_profile(
    profile: str,
    *,
    turns: int,
    workspace: Path,
    pike_agent_dir: Path,
    pi_agent_dir: Path,
    server: ScriptedLongSessionServer,
    env: dict[str, str],
) -> dict[str, Any]:
    server.reset(turns)
    pike_mode = is_pike_profile(profile)
    mode = interactive_headless_mode(profile)

    if pike_mode:
        cmd = [
            PIKE_BIN,
            "--agent-dir", str(pike_agent_dir),
            "--no-daemon",
            "--no-session",
            "--offline",
            "--no-approve",
            "--no-mcp",
            "--no-context-files",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            "--provider", "localbench",
            "--model", "bench-model",
            "--mode", mode,
        ]
    else:
        cmd = [
            PI_BIN,
            "--agent-dir", str(pi_agent_dir),
            "--no-session",
            "--offline",
            "--no-extensions",
            "--no-mcp",
            "--no-context-files",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            "--provider", "localbench",
            "--model", "bench-model",
            "--mode", mode,
        ]

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=str(workspace),
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None
    fd = proc.stdout.fileno()
    buf = bytearray()

    checkpoints = sorted({1, max(1, turns // 4), max(1, turns // 2), max(1, (3 * turns) // 4), turns})
    pss_checkpoints: dict[str, float | None] = {}
    rss_checkpoints: dict[str, float | None] = {}
    peak_pss_kb = 0
    tool_latencies_ms: list[float] = []
    active_tool_t0: float | None = None
    completed_tools = 0
    tool_errors = 0

    def sample_mem(label: str | None = None) -> None:
        nonlocal peak_pss_kb
        pss = read_proc_pss_kb(proc.pid)
        rss = _read_proc_rss_kb(proc.pid)
        if pss is not None and pss > peak_pss_kb:
            peak_pss_kb = pss
        if label is not None:
            pss_checkpoints[label] = round(pss / 1024.0, 2) if pss is not None else None
            rss_checkpoints[label] = round(rss / 1024.0, 2) if rss is not None else None

    def read_until(predicate, timeout_s: float) -> bool:
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            while b"\n" in buf:
                nl = buf.index(b"\n")
                raw = bytes(buf[:nl]).strip()
                del buf[: nl + 1]
                if not raw:
                    continue
                try:
                    obj = json.loads(raw.decode("utf-8", errors="replace"))
                except json.JSONDecodeError:
                    continue
                if predicate(obj):
                    return True
            remaining = max(0.0, deadline - time.perf_counter())
            ready, _, _ = select.select([fd], [], [], min(0.1, remaining))
            if not ready:
                if proc.poll() is not None:
                    return False
                continue
            chunk = os.read(fd, 131072)
            if not chunk:
                return False
            buf.extend(chunk)
        return False

    init_req = make_init_request(profile, "init-1", history_projection="metadata_only")
    proc.stdin.write((json.dumps(init_req, separators=(",", ":")) + "\n").encode("utf-8"))
    proc.stdin.flush()

    ok_resp = read_until(lambda o: o.get("type") == "response" and o.get("id") == "init-1", 30.0)
    ok_ready = (read_until(is_host_snapshot_event, 30.0) if (pike_mode and ok_resp) else ok_resp)
    ready_ms = round((time.perf_counter() - t0) * 1000.0, 2)
    sample_mem("idle")

    settled = False
    t_prompt0 = time.perf_counter()
    if ok_ready:
        prompt_req = make_prompt_request(profile, "p-1", f"Inspect {turns} modules sequentially.")
        proc.stdin.write((json.dumps(prompt_req, separators=(",", ":")) + "\n").encode("utf-8"))
        proc.stdin.flush()

        def on_ev(obj: dict[str, Any]) -> bool:
            nonlocal active_tool_t0, completed_tools, tool_errors
            patch = host_patch(obj)
            if patch is not None:
                pkind = patch.get("kind")
                if pkind == "tool_started":
                    active_tool_t0 = time.perf_counter()
                elif pkind == "tool_completed":
                    if active_tool_t0 is not None:
                        tool_latencies_ms.append((time.perf_counter() - active_tool_t0) * 1000.0)
                        active_tool_t0 = None
                    completed_tools += 1
                    rec = patch.get("record") or {}
                    if not rec.get("success", False):
                        tool_errors += 1
                    if completed_tools in checkpoints:
                        sample_mem(f"turn_{completed_tools}")
                elif pkind == "run_finished":
                    return True
                return False
            etype = obj.get("type")
            if etype == "tool_execution_start":
                active_tool_t0 = time.perf_counter()
            elif etype == "tool_execution_end":
                if active_tool_t0 is not None:
                    tool_latencies_ms.append((time.perf_counter() - active_tool_t0) * 1000.0)
                    active_tool_t0 = None
                completed_tools += 1
                if obj.get("isError"):
                    tool_errors += 1
                if completed_tools in checkpoints:
                    sample_mem(f"turn_{completed_tools}")
            elif is_run_settled_event(obj):
                return True
            return False

        settled = read_until(on_ev, max(60.0, turns * 1.5))

    total_wall_ms = round((time.perf_counter() - t_prompt0) * 1000.0, 2)
    sample_mem("final")
    self_cpu_ms = _read_proc_cpu_ms(proc.pid)

    try:
        proc.stdin.close()
    except OSError:
        pass
    err_bytes = proc.stderr.read()
    proc.stdout.close()
    proc.stderr.close()
    try:
        rc = proc.wait(timeout=10.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait(timeout=5.0)

    srv = server.snapshot()
    pss_t1 = pss_checkpoints.get("turn_1")
    pss_final = pss_checkpoints.get(f"turn_{turns}") or pss_checkpoints.get("final")
    pss_growth_mb = (
        round(pss_final - pss_t1, 2)
        if (pss_t1 is not None and pss_final is not None)
        else None
    )
    ok = (
        rc == 0
        and ok_ready
        and settled
        and completed_tools == turns
        and tool_errors == 0
        and srv["requests"] == turns + 1
    )
    return {
        "profile": profile,
        "all_ok": ok,
        "rc": rc,
        "turns": turns,
        "completed_tools": completed_tools,
        "tool_errors": tool_errors,
        "ready_ms": ready_ms,
        "total_wall_ms": total_wall_ms,
        "per_turn_ms_median": round(statistics.median(tool_latencies_ms), 2) if tool_latencies_ms else None,
        "per_turn_ms_p95": round(sorted(tool_latencies_ms)[int(0.95 * (len(tool_latencies_ms) - 1))], 2)
        if tool_latencies_ms
        else None,
        "self_cpu_ms": self_cpu_ms,
        "peak_pss_mb": round(peak_pss_kb / 1024.0, 2) if peak_pss_kb > 0 else None,
        "pss_growth_mb": pss_growth_mb,
        "pss_checkpoints_mb": pss_checkpoints,
        "rss_checkpoints_mb": rss_checkpoints,
        "kv_cache": srv,
        "stderr_len": len(err_bytes),
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "long")
    parser.add_argument("--turns", type=int, default=100, help="Scripted tool-use turns (default: 100)")
    parser.add_argument("--pike-only", action="store_true", help="Run only Pike (skip Pi)")
    args = parser.parse_args(argv)
    if args.turns < 1:
        parser.error("--turns must be >= 1")
    return args


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-long-")
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    workspace = generate_long_session_workspace(TMP_ROOT / "workspace", num_files=100)
    pike_agent_dir = TMP_ROOT / "pike-agent"
    pi_agent_dir = TMP_ROOT / "pi-agent"
    server = ScriptedLongSessionServer(args.turns)
    write_provider_config(pike_agent_dir, server.base_url)
    write_pi_loopback_models(pi_agent_dir, server.base_url)
    env = make_clean_env(pike_agent_dir)
    env["PI_OFFLINE"] = "1"

    summary: dict[str, Any] = {
        "turns": args.turns,
        "profiles": {},
        "cleanup_verified": False,
    }
    try:
        profiles = ("pike",) if args.pike_only else ("pike", "pi_clean")
        for prof in profiles:
            res = run_long_session_for_profile(
                prof,
                turns=args.turns,
                workspace=workspace,
                pike_agent_dir=pike_agent_dir,
                pi_agent_dir=pi_agent_dir,
                server=server,
                env=env,
            )
            summary["profiles"][prof] = res
            kv = res["kv_cache"]
            print(
                f"[long/{prof}] ok={res['all_ok']} turns={res['completed_tools']}/{args.turns} "
                f"wall={res['total_wall_ms']}ms cpu={res['self_cpu_ms']}ms "
                f"peak_pss={res['peak_pss_mb']}MB growth={res['pss_growth_mb']}MB "
                f"prefix_mutations={kv['prefix_mutations']} (sys={kv['system_mutations']} tools={kv['tools_mutations']})",
                flush=True,
            )
    finally:
        server.close()
        shutil.rmtree(TMP_ROOT, ignore_errors=True)
        summary["cleanup_verified"] = not TMP_ROOT.exists()

    summary_path = OUT_DIR / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"[long] Saved {summary_path} | cleanup_verified={summary['cleanup_verified']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
