#!/usr/bin/env python3
"""Pike (Release, 4169f24) vs Pi (Clean & Default) Regression + Stress Benchmark Harness (v2)."""

from __future__ import annotations

import argparse
import json
import os
import select
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path
from typing import Any

try:
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
except ImportError:  # Direct execution: python3 scripts/bench/bench_core.py
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
OPENCODE_REPO = str(REPO_ROOT)
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "core"
WORKTREE_PREFIX = None
TMP_ROOT = None

PROVIDER = os.environ.get("PIKE_BENCH_PROVIDER", "magpie")
MODEL = os.environ.get(
    "PIKE_BENCH_MODEL", "opencode-go/deepseek-v4.1-flash"
)
THINKING = os.environ.get("PIKE_BENCH_THINKING", "high")

CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])


def common_args(
    profile: str,
    mode: str,
    no_session: bool = True,
    session_dir: str | None = None,
) -> list[str]:
    base_model = ["--provider", PROVIDER, "--model", MODEL, "--thinking", THINKING]
    sess = ["--no-session"] if no_session else (["--session-dir", session_dir] if session_dir else [])
    if profile == "pike":
        return [
            PIKE_BIN,
            "--agent-dir", str(TMP_ROOT / "pike-agent"),
            "--no-context-files", "--no-approve",
            "--mode", mode,
            *sess,
            "--no-mcp", "--no-skills", "--no-prompt-templates", "--no-themes",
            *base_model,
        ]
    if profile == "pi_clean":
        return [
            PI_BIN,
            "--agent-dir", str(TMP_ROOT / "pi-clean-agent"),
            "--no-context-files",
            "--mode", mode,
            *sess,
            "--no-extensions", "--no-mcp", "--no-skills", "--no-prompt-templates", "--no-themes",
            *base_model,
        ]
    if profile == "pi_default":
        return [
            PI_BIN,
            "--agent-dir", str(TMP_ROOT / "pi-default-agent"),
            "--no-context-files",
            "--mode", mode,
            *sess,
            *base_model,
        ]
    raise ValueError(f"Unknown profile: {profile}")


def read_proc_status(pid: int) -> dict[str, int]:
    info: dict[str, int] = {}
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith((
                    "VmRSS:",
                    "VmHWM:",
                    "VmSize:",
                    "Threads:",
                    "voluntary_ctxt_switches:",
                    "nonvoluntary_ctxt_switches:",
                )):
                    parts = line.split()
                    info[parts[0].rstrip(":")] = int(parts[1])
    except OSError:
        pass
    return info


def read_proc_state(pid: int) -> str | None:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("State:"):
                    return line.split()[1]
    except OSError:
        pass
    return None


def read_proc_pss_kb(pid: int) -> int | None:
    try:
        with open(f"/proc/{pid}/smaps_rollup", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("Pss:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return None


def read_proc_stat(pid: int) -> tuple[float, float, float, float] | None:
    """Returns (utime_s, stime_s, cutime_s, cstime_s)."""
    try:
        with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as f:
            data = f.read()
        rparen = data.rfind(")")
        fields = data[rparen + 2:].split()
        utime = int(fields[11]) / CLK_TCK
        stime = int(fields[12]) / CLK_TCK
        cutime = int(fields[13]) / CLK_TCK
        cstime = int(fields[14]) / CLK_TCK
        return (utime, stime, cutime, cstime)
    except (OSError, IndexError, ValueError):
        return None


def count_fds(pid: int) -> int:
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return 0


def find_descendants(root_pid: int) -> list[int]:
    children_map: dict[int, list[int]] = {}
    try:
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            pid = int(entry)
            try:
                with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as f:
                    data = f.read()
                rparen = data.rfind(")")
                ppid = int(data[rparen + 2:].split()[1])
                children_map.setdefault(ppid, []).append(pid)
            except (OSError, IndexError, ValueError):
                continue
    except OSError:
        return []
    result: list[int] = []
    stack = list(children_map.get(root_pid, []))
    while stack:
        p = stack.pop()
        result.append(p)
        stack.extend(children_map.get(p, []))
    return result


def find_procs_with_env_marker(marker_key: str, marker_val: str) -> list[dict[str, Any]]:
    needle = f"{marker_key}={marker_val}".encode("utf-8")
    matches: list[dict[str, Any]] = []
    my_pid = os.getpid()
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid == my_pid:
            continue
        try:
            with open(f"/proc/{pid}/environ", "rb") as f:
                env_bytes = f.read()
            if needle not in env_bytes:
                continue
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmdline = f.read().replace(b"\x00", b" ").decode("utf-8", errors="replace").strip()
            state = read_proc_state(pid) or "?"
            matches.append({"pid": pid, "state": state, "cmdline": cmdline})
        except OSError:
            continue
    return matches


class ProcSampler:
    def __init__(self, pid: int, interval_s: float = 0.025, record_timeline: bool = False):
        self.pid = pid
        self.interval_s = interval_s
        self.record_timeline = record_timeline
        self.stop_event = threading.Event()
        self.t0 = time.perf_counter()
        self.phase = "run"

        self.rss_samples_kb: list[int] = []
        self.pss_samples_kb: list[int] = []
        self.tree_rss_samples_kb: list[int] = []
        self.max_hwm_kb = 0
        self.max_threads = 0
        self.max_fds = 0
        self.max_children = 0
        self.last_stat: tuple[float, float, float, float] | None = None
        self.last_status: dict[str, int] = {}
        self.timeline: list[dict[str, Any]] = []
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self.stop_event.set()
        self._thread.join(timeout=2.0)

    def _sample_once(self) -> None:
        st = read_proc_status(self.pid)
        if not st:
            return
        self.last_status = st
        rss = st.get("VmRSS", 0)
        hwm = st.get("VmHWM", 0)
        threads = st.get("Threads", 0)
        fds = count_fds(self.pid)
        pss = read_proc_pss_kb(self.pid)
        cpu = read_proc_stat(self.pid)
        if cpu is not None:
            self.last_stat = cpu

        desc = find_descendants(self.pid)
        child_rss = 0
        for cpid in desc:
            cst = read_proc_status(cpid)
            child_rss += cst.get("VmRSS", 0)
        tree_rss = rss + child_rss

        self.rss_samples_kb.append(rss)
        if pss is not None:
            self.pss_samples_kb.append(pss)
        self.tree_rss_samples_kb.append(tree_rss)
        self.max_hwm_kb = max(self.max_hwm_kb, hwm, rss)
        self.max_threads = max(self.max_threads, threads)
        self.max_fds = max(self.max_fds, fds)
        self.max_children = max(self.max_children, len(desc))

        if self.record_timeline:
            self.timeline.append({
                "t_s": round(time.perf_counter() - self.t0, 3),
                "phase": self.phase,
                "self_rss_mb": round(rss / 1024, 2),
                "self_pss_mb": round(pss / 1024, 2) if pss is not None else None,
                "tree_rss_mb": round(tree_rss / 1024, 2),
                "threads": threads,
                "fds": fds,
                "children": len(desc),
                "self_cpu_s": round((cpu[0] + cpu[1]), 4) if cpu else None,
                "child_cpu_s": round((cpu[2] + cpu[3]), 4) if cpu else None,
            })

    def _run(self) -> None:
        while not self.stop_event.is_set():
            self._sample_once()
            self.stop_event.wait(self.interval_s)

    def summary(self, wall_s: float) -> dict[str, Any]:
        utime, stime, cutime, cstime = self.last_stat or (0.0, 0.0, 0.0, 0.0)
        self_cpu = utime + stime
        child_cpu = cutime + cstime
        return {
            "self_peak_rss_mb": round(self.max_hwm_kb / 1024, 2),
            "self_mean_rss_mb": round(statistics.mean(self.rss_samples_kb) / 1024, 2) if self.rss_samples_kb else 0.0,
            "self_end_rss_mb": round(self.rss_samples_kb[-1] / 1024, 2) if self.rss_samples_kb else 0.0,
            "self_peak_pss_mb": round(max(self.pss_samples_kb) / 1024, 2) if self.pss_samples_kb else None,
            "self_mean_pss_mb": round(statistics.mean(self.pss_samples_kb) / 1024, 2) if self.pss_samples_kb else None,
            "tree_peak_rss_mb": round(max(self.tree_rss_samples_kb) / 1024, 2) if self.tree_rss_samples_kb else 0.0,
            "self_utime_ms": round(utime * 1000, 1),
            "self_stime_ms": round(stime * 1000, 1),
            "self_cpu_ms": round(self_cpu * 1000, 1),
            "self_cpu_pct": round((self_cpu / wall_s) * 100, 2) if wall_s > 0 else 0.0,
            "child_cpu_ms": round(child_cpu * 1000, 1),
            "total_cpu_ms": round((self_cpu + child_cpu) * 1000, 1),
            "max_threads": self.max_threads,
            "max_fds": self.max_fds,
            "max_children": self.max_children,
            "vol_ctx_switches": self.last_status.get("voluntary_ctxt_switches", 0),
            "nonvol_ctx_switches": self.last_status.get("nonvoluntary_ctxt_switches", 0),
            "samples": len(self.rss_samples_kb),
        }


def run_micro_posix_spawn(cmd: list[str], cwd: str, repeats: int = 5) -> dict[str, Any]:
    """Use tiny C helper (mini_rusage, posix_spawn + wait4) so child ru_maxrss never inherits Python's ~20MB RSS."""
    helper = TMP_ROOT / "mini_rusage"
    if not helper.exists():
        subprocess.run(
            [os.environ.get("CC", "cc"), "-O2", "-std=c11", "-Wall", "-Wextra",
             str(Path(__file__).with_name("mini_rusage.c")), "-o", str(helper)],
            check=True,
        )
    walls_ms: list[float] = []
    maxrss_mb: list[float] = []
    utime_ms: list[float] = []
    stime_ms: list[float] = []
    rc_last = 0
    for _ in range(repeats):
        out = subprocess.check_output([str(helper), *cmd], cwd=cwd, text=True).strip()
        rec = json.loads(out)
        rc_last = int(rec["rc"])
        walls_ms.append(float(rec["wall_ms"]))
        maxrss_mb.append(float(rec["maxrss_kb"]) / 1024.0)
        utime_ms.append(float(rec["utime_ms"]))
        stime_ms.append(float(rec["stime_ms"]))
    return {
        "rc": rc_last,
        "repeats": repeats,
        "wall_ms_median": round(statistics.median(walls_ms), 2),
        "wall_ms_min": round(min(walls_ms), 2),
        "wall_ms_max": round(max(walls_ms), 2),
        "maxrss_mb_median": round(statistics.median(maxrss_mb), 2),
        "utime_ms_median": round(statistics.median(utime_ms), 2),
        "stime_ms_median": round(statistics.median(stime_ms), 2),
        "cpu_ms_median": round(statistics.median([u + s for u, s in zip(utime_ms, stime_ms)]), 2),
    }


def measure_rpc_startup_idle(profile: str, cwd: str, repeats: int = 3) -> dict[str, Any]:
    ready_ms_list: list[float] = []
    idle_rss_list: list[float] = []
    idle_pss_list: list[float] = []
    idle_threads_list: list[int] = []
    idle_fds_list: list[int] = []
    idle_cpu_ms_list: list[float] = []

    cmd = common_args(profile, mode="rpc", no_session=True)
    for _ in range(repeats):
        t0 = time.perf_counter()
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        assert proc.stdin and proc.stdout
        req = json.dumps({"id": "init-1", "type": "get_state"}) + "\n"
        proc.stdin.write(req.encode("utf-8"))
        proc.stdin.flush()

        ready_s = None
        buf = b""
        deadline = time.perf_counter() + 30.0
        while time.perf_counter() < deadline:
            r, _, _ = select.select([proc.stdout], [], [], 0.2)
            if r:
                chunk = os.read(proc.stdout.fileno(), 65536)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    try:
                        evt = json.loads(line.decode("utf-8", errors="replace"))
                        if evt.get("type") == "response" and evt.get("id") == "init-1":
                            ready_s = time.perf_counter() - t0
                            break
                    except json.JSONDecodeError:
                        pass
                if ready_s is not None:
                    break

        time.sleep(0.3)
        st = read_proc_status(proc.pid)
        pss = read_proc_pss_kb(proc.pid)
        cpu = read_proc_stat(proc.pid)
        fds = count_fds(proc.pid)

        try:
            proc.stdin.close()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
            proc.wait()

        if ready_s is not None:
            ready_ms_list.append(ready_s * 1000.0)
        idle_rss_list.append(st.get("VmRSS", 0) / 1024.0)
        if pss is not None:
            idle_pss_list.append(pss / 1024.0)
        idle_threads_list.append(st.get("Threads", 0))
        idle_fds_list.append(fds)
        if cpu:
            idle_cpu_ms_list.append((cpu[0] + cpu[1]) * 1000.0)

    return {
        "profile": profile,
        "repeats": repeats,
        "rpc_ready_ms_median": round(statistics.median(ready_ms_list), 2) if ready_ms_list else None,
        "rpc_ready_ms_all": [round(x, 2) for x in ready_ms_list],
        "idle_rss_mb_median": round(statistics.median(idle_rss_list), 2) if idle_rss_list else None,
        "idle_pss_mb_median": round(statistics.median(idle_pss_list), 2) if idle_pss_list else None,
        "idle_threads_median": int(statistics.median(idle_threads_list)) if idle_threads_list else None,
        "idle_fds_median": int(statistics.median(idle_fds_list)) if idle_fds_list else None,
        "startup_cpu_ms_median": round(statistics.median(idle_cpu_ms_list), 2) if idle_cpu_ms_list else None,
    }


def parse_jsonl_events(events: list[tuple[float, dict[str, Any]]]) -> dict[str, Any]:
    agent_start_s: float | None = None
    first_token_s: float | None = None
    first_text_s: float | None = None
    first_thinking_s: float | None = None
    turns = 0
    tool_calls: dict[str, int] = {}
    tool_errors = 0
    tool_durations_ms: list[float] = []
    active_tool_starts: dict[str, float] = {}

    total_input = 0
    total_output = 0
    total_cache_read = 0
    total_cache_write = 0
    total_reasoning = 0
    total_tokens = 0
    total_cost = 0.0
    per_turn_usage: list[dict[str, Any]] = []
    stop_reason: str | None = None
    last_assistant_text = ""
    thinking_chars = 0
    text_chars = 0

    for rel_s, evt in events:
        etype = evt.get("type")
        if etype == "agent_start" and agent_start_s is None:
            agent_start_s = rel_s
        elif etype == "turn_start":
            turns += 1
        elif etype == "message_update":
            ame = evt.get("assistantMessageEvent") or {}
            atype = ame.get("type")
            if atype in ("text_delta", "thinking_delta", "toolcall_start", "toolcall_delta"):
                if first_token_s is None:
                    first_token_s = rel_s
            if atype == "text_delta":
                delta = ame.get("delta", "")
                if delta and first_text_s is None:
                    first_text_s = rel_s
                text_chars += len(delta)
            elif atype == "thinking_delta":
                delta = ame.get("delta", "")
                if delta and first_thinking_s is None:
                    first_thinking_s = rel_s
                thinking_chars += len(delta)
        elif etype == "tool_execution_start":
            tname = evt.get("toolName") or evt.get("name") or "unknown"
            tid = evt.get("toolCallId") or f"{tname}-{len(active_tool_starts)}"
            tool_calls[tname] = tool_calls.get(tname, 0) + 1
            active_tool_starts[tid] = rel_s
        elif etype == "tool_execution_end":
            tid = evt.get("toolCallId") or ""
            if tid in active_tool_starts:
                tool_durations_ms.append((rel_s - active_tool_starts.pop(tid)) * 1000.0)
            if evt.get("isError"):
                tool_errors += 1
        elif etype == "turn_end":
            msg = evt.get("message") or {}
            usage = msg.get("usage") or {}
            if usage:
                inp = int(usage.get("input", 0) or 0)
                outp = int(usage.get("output", 0) or 0)
                cr = int(usage.get("cacheRead", 0) or 0)
                cw = int(usage.get("cacheWrite", 0) or 0)
                reas = int(usage.get("reasoning", 0) or 0)
                tot = int(usage.get("totalTokens", 0) or (inp + outp + cr + cw))
                cost_obj = usage.get("cost") or {}
                cost = float(cost_obj.get("total", 0.0) or 0.0)
                total_input += inp
                total_output += outp
                total_cache_read += cr
                total_cache_write += cw
                total_reasoning += reas
                total_tokens += tot
                total_cost += cost
                turn_prompt = inp + cr
                turn_hit = round((cr / turn_prompt) * 100, 1) if turn_prompt > 0 else 0.0
                per_turn_usage.append({
                    "input": inp,
                    "output": outp,
                    "cacheRead": cr,
                    "cacheWrite": cw,
                    "reasoning": reas,
                    "totalTokens": tot,
                    "cache_hit_pct": turn_hit,
                    "cost": cost,
                })
            if msg.get("stopReason"):
                stop_reason = msg.get("stopReason")
            content = msg.get("content")
            if isinstance(content, list):
                txt = "".join(
                    b.get("text", "") for b in content
                    if isinstance(b, dict) and b.get("type") == "text"
                )
                if txt.strip():
                    last_assistant_text = txt
            elif isinstance(content, str) and content.strip():
                last_assistant_text = content

    total_prompt_tokens = total_input + total_cache_read
    cache_hit_pct = round((total_cache_read / total_prompt_tokens) * 100, 1) if total_prompt_tokens > 0 else 0.0
    t01_hit_pct = per_turn_usage[0]["cache_hit_pct"] if per_turn_usage else 0.0
    in_session_collapses = sum(
        1 for i, u in enumerate(per_turn_usage)
        if i >= 1 and u["cacheRead"] == 0 and u["input"] > 0
    )
    steady_turns = per_turn_usage[1:]
    steady_cr = sum(u["cacheRead"] for u in steady_turns)
    steady_inp = sum(u["input"] for u in steady_turns)
    steady_hit_pct = round((steady_cr / (steady_cr + steady_inp)) * 100, 1) if (steady_cr + steady_inp) > 0 else 0.0

    return {
        "agent_start_ms": round(agent_start_s * 1000, 1) if agent_start_s is not None else None,
        "ttft_ms": round(first_token_s * 1000, 1) if first_token_s is not None else None,
        "first_thinking_ms": round(first_thinking_s * 1000, 1) if first_thinking_s is not None else None,
        "first_text_ms": round(first_text_s * 1000, 1) if first_text_s is not None else None,
        "turns": turns,
        "total_tool_calls": sum(tool_calls.values()),
        "tool_calls_by_name": tool_calls,
        "tool_errors": tool_errors,
        "tool_exec_total_ms": round(sum(tool_durations_ms), 1),
        "tokens": {
            "input": total_input,
            "output": total_output,
            "cache_read": total_cache_read,
            "cache_write": total_cache_write,
            "reasoning": total_reasoning,
            "total": total_tokens,
            "cache_hit_pct": cache_hit_pct,
            "t01_cache_hit_pct": t01_hit_pct,
            "steady_cache_hit_pct": steady_hit_pct,
            "in_session_cache_collapses": in_session_collapses,
        },
        "reported_cost_usd": round(total_cost, 6),
        "per_turn_usage": per_turn_usage,
        "stop_reason": stop_reason,
        "thinking_chars": thinking_chars,
        "text_chars": text_chars,
        "final_text": last_assistant_text,
    }


def run_print_scenario(
    scenario_id: str,
    profile: str,
    prompt: str,
    cwd: str,
    timeout_s: int = 300,
) -> dict[str, Any]:
    cmd = [*common_args(profile, mode="json", no_session=True), "-p", prompt]
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    log_path = OUT_DIR / f"{scenario_id}_{profile}.jsonl"
    err_path = OUT_DIR / f"{scenario_id}_{profile}.err"
    ans_path = OUT_DIR / f"{scenario_id}_{profile}.answer.md"

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdout and proc.stderr
    sampler = ProcSampler(proc.pid, interval_s=0.025, record_timeline=True)
    sampler.start()

    events: list[tuple[float, dict[str, Any]]] = []
    stderr_chunks: list[bytes] = []

    def read_stderr() -> None:
        while True:
            chunk = proc.stderr.read(4096)
            if not chunk:
                break
            stderr_chunks.append(chunk)

    err_thread = threading.Thread(target=read_stderr, daemon=True)
    err_thread.start()

    timed_out = False
    raw_lines: list[bytes] = []
    buf = b""
    while True:
        if time.perf_counter() - t0 > timeout_s:
            timed_out = True
            proc.kill()
            break
        r, _, _ = select.select([proc.stdout], [], [], 0.2)
        if r:
            chunk = os.read(proc.stdout.fileno(), 65536)
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                raw_lines.append(line)
                now = time.perf_counter() - t0
                try:
                    evt = json.loads(line.decode("utf-8", errors="replace"))
                    events.append((now, evt))
                except json.JSONDecodeError:
                    pass
        elif proc.poll() is not None:
            rest = proc.stdout.read()
            if rest:
                buf += rest
                for line in buf.splitlines():
                    raw_lines.append(line)
                    now = time.perf_counter() - t0
                    try:
                        evt = json.loads(line.decode("utf-8", errors="replace"))
                        events.append((now, evt))
                    except json.JSONDecodeError:
                        pass
            break

    proc.wait()
    wall_s = time.perf_counter() - t0
    sampler.stop()
    err_thread.join(timeout=2.0)

    log_path.write_bytes(b"\n".join(raw_lines) + b"\n")
    stderr_text = b"".join(stderr_chunks).decode("utf-8", errors="replace")
    err_path.write_text(stderr_text, encoding="utf-8")

    parsed = parse_jsonl_events(events)
    ans_path.write_text(parsed["final_text"], encoding="utf-8")
    proc_stats = sampler.summary(wall_s)

    out_tok = parsed["tokens"]["output"]
    tok_per_s = round(out_tok / wall_s, 1) if wall_s > 0 else 0.0

    (OUT_DIR / f"{scenario_id}_{profile}.timeline.json").write_text(
        json.dumps(sampler.timeline), encoding="utf-8"
    )
    return {
        "scenario": scenario_id,
        "profile": profile,
        "rc": proc.returncode,
        "timed_out": timed_out,
        "wall_s": round(wall_s, 2),
        "output_tok_per_s": tok_per_s,
        "proc": proc_stats,
        "agent": {k: v for k, v in parsed.items() if k != "final_text"},
        "answer_chars": len(parsed["final_text"]),
        "stderr_len": len(stderr_text),
        "log_path": str(log_path),
        "answer_path": str(ans_path),
        "timeline_points": len(sampler.timeline),
    }


def run_rpc_multiturn_scenario(
    scenario_id: str,
    profile: str,
    prompts: list[str],
    cwd: str,
    timeout_per_turn_s: int = 240,
    *,
    session_dir: Path | None = None,
    extra_args: list[str] | None = None,
    cmd: list[str] | None = None,
    out_dir: Path | None = None,
    file_stem: str | None = None,
    sample_interval_s: float = 0.05,
    record_idle_checkpoints: bool = True,
    event_parser=None,
) -> dict[str, Any]:
    if session_dir is not None:
        if session_dir.exists():
            shutil.rmtree(session_dir)
        session_dir.mkdir(parents=True, exist_ok=True)
    if cmd is None:
        cmd = [
            *common_args(
                profile,
                mode="rpc",
                no_session=(session_dir is None),
                session_dir=str(session_dir) if session_dir is not None else None,
            ),
            *(extra_args or []),
        ]
    target_out_dir = out_dir or OUT_DIR
    target_out_dir.mkdir(parents=True, exist_ok=True)
    stem = file_stem or f"{scenario_id}_{profile}"
    parser = event_parser or parse_jsonl_events
    log_path = target_out_dir / f"{stem}.jsonl"
    err_path = target_out_dir / f"{stem}.err"

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdin and proc.stdout and proc.stderr
    sampler = ProcSampler(proc.pid, interval_s=sample_interval_s, record_timeline=True)
    sampler.phase = "startup"
    sampler.start()

    stderr_chunks: list[bytes] = []

    def read_stderr() -> None:
        while True:
            chunk = proc.stderr.read(4096)
            if not chunk:
                break
            stderr_chunks.append(chunk)

    err_thread = threading.Thread(target=read_stderr, daemon=True)
    err_thread.start()

    raw_lines: list[bytes] = []
    buf = b""

    def read_until(predicate, timeout_s: float) -> tuple[bool, list[tuple[float, dict[str, Any]]]]:
        nonlocal buf
        collected: list[tuple[float, dict[str, Any]]] = []
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                raw_lines.append(line)
                now = time.perf_counter() - t0
                try:
                    evt = json.loads(line.decode("utf-8", errors="replace"))
                    collected.append((now, evt))
                    if predicate(evt):
                        return True, collected
                except json.JSONDecodeError:
                    pass
            r, _, _ = select.select([proc.stdout], [], [], 0.2)
            if r:
                chunk = os.read(proc.stdout.fileno(), 65536)
                if not chunk:
                    return False, collected
                buf += chunk
            elif proc.poll() is not None:
                return False, collected
        return False, collected

    ok_init = False
    try:
        proc.stdin.write((json.dumps({"id": "state-0", "type": "get_state"}) + "\n").encode("utf-8"))
        proc.stdin.flush()
        ok_init, _ = read_until(lambda e: e.get("type") == "response" and e.get("id") == "state-0", 30.0)
    except OSError:
        ok_init = False
    ready_ms = round((time.perf_counter() - t0) * 1000.0, 1)

    idle_rss_checkpoints: list[dict[str, Any]] = []
    if record_idle_checkpoints and ok_init:
        sampler.phase = "idle_0"
        time.sleep(0.4)
        st0 = read_proc_status(proc.pid)
        idle_rss_checkpoints.append({
            "phase": "idle_0",
            "rss_mb": round(st0.get("VmRSS", 0) / 1024, 2),
            "pss_mb": round((read_proc_pss_kb(proc.pid) or 0) / 1024, 2),
            "threads": st0.get("Threads", 0),
            "fds": count_fds(proc.pid),
        })

    turn_results: list[dict[str, Any]] = []
    all_events: list[tuple[float, dict[str, Any]]] = []
    timed_out = False

    if ok_init:
        for idx, prompt in enumerate(prompts, start=1):
            sampler.phase = f"turn_{idx}"
            turn_t0 = time.perf_counter()
            cpu_before = read_proc_stat(proc.pid) or (0.0, 0.0, 0.0, 0.0)

            req = {"id": f"prompt-{idx}", "type": "prompt", "message": prompt}
            try:
                proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
                proc.stdin.flush()
            except OSError:
                timed_out = True
                break

            ok_turn, evts = read_until(lambda e: e.get("type") == "agent_settled", timeout_per_turn_s)
            turn_wall_s = time.perf_counter() - turn_t0
            cpu_after = read_proc_stat(proc.pid) or cpu_before
            all_events.extend(evts)
            if not ok_turn:
                timed_out = True

            rel_offset = turn_t0 - t0
            rel_evts = [(max(0.0, ts - rel_offset), e) for ts, e in evts]
            parsed = parser(rel_evts)
            ans_path = target_out_dir / f"{stem}_turn{idx}.answer.md"
            ans_path.write_text(parsed["final_text"], encoding="utf-8")

            turn_results.append({
                "user_turn": idx,
                "completed": ok_turn,
                "wall_s": round(turn_wall_s, 2),
                "answer_chars": len(parsed["final_text"]),
                "answer_path": str(ans_path),
                "self_cpu_ms": round(((cpu_after[0] + cpu_after[1]) - (cpu_before[0] + cpu_before[1])) * 1000, 1),
                "child_cpu_ms": round(((cpu_after[2] + cpu_after[3]) - (cpu_before[2] + cpu_before[3])) * 1000, 1),
                "agent": {k: v for k, v in parsed.items() if k != "final_text"},
            })

            if not ok_turn:
                break

            if record_idle_checkpoints:
                sampler.phase = f"idle_{idx}"
                time.sleep(0.5)
                sti = read_proc_status(proc.pid)
                idle_rss_checkpoints.append({
                    "phase": f"idle_{idx}",
                    "rss_mb": round(sti.get("VmRSS", 0) / 1024, 2),
                    "pss_mb": round((read_proc_pss_kb(proc.pid) or 0) / 1024, 2),
                    "threads": sti.get("Threads", 0),
                    "fds": count_fds(proc.pid),
                })

    try:
        proc.stdin.close()
        proc.wait(timeout=10)
    except Exception:
        proc.kill()
        proc.wait()

    total_wall_s = time.perf_counter() - t0
    sampler.stop()
    err_thread.join(timeout=2.0)

    log_path.write_bytes(b"\n".join(raw_lines) + b"\n")
    stderr_text = b"".join(stderr_chunks).decode("utf-8", errors="replace")
    err_path.write_text(stderr_text, encoding="utf-8")
    (target_out_dir / f"{stem}.timeline.json").write_text(
        json.dumps(sampler.timeline), encoding="utf-8"
    )

    overall_parsed = parser(all_events)
    return {
        "scenario": scenario_id,
        "profile": profile,
        "ok_init": ok_init,
        "rpc_ready_ms": ready_ms,
        "rc": proc.returncode,
        "timed_out": timed_out,
        "total_wall_s": round(total_wall_s, 2),
        "proc": sampler.summary(total_wall_s),
        "idle_checkpoints": idle_rss_checkpoints,
        "turns": turn_results,
        "overall_agent": {k: v for k, v in overall_parsed.items() if k != "final_text"},
        "stderr_len": len(stderr_text),
        "log_path": str(log_path),
    }


def setup_worktrees(tag: str) -> dict[str, str]:
    paths: dict[str, str] = {}
    for name in ("pike", "pi_clean"):
        wt = Path(f"{WORKTREE_PREFIX}-{tag}-{name}")
        if wt.exists():
            subprocess.run(
                ["git", "-C", OPENCODE_REPO, "worktree", "remove", "--force", str(wt)],
                check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            shutil.rmtree(wt, ignore_errors=True)
        subprocess.run(
            ["git", "-C", OPENCODE_REPO, "worktree", "add", "--detach", str(wt), "HEAD"],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        paths[name] = str(wt)
    return paths


def cleanup_worktrees(paths: dict[str, str]) -> None:
    for wt in paths.values():
        subprocess.run(
            ["git", "-C", OPENCODE_REPO, "worktree", "remove", "--force", wt],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        shutil.rmtree(wt, ignore_errors=True)
    subprocess.run(
        ["git", "-C", OPENCODE_REPO, "worktree", "prune"],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


# ---------------------------------------------------------------------------
# M0: Offline Micro-benchmarks
# ---------------------------------------------------------------------------
def run_m0() -> dict[str, Any]:
    print("=== Running M0: Offline Micro-benchmarks (posix_spawn + /proc) ===", flush=True)
    pike_size_bytes = os.path.getsize(PIKE_BIN)
    pike_size_mb = round(pike_size_bytes / (1024 * 1024), 2)
    node_bin = shutil.which("node") or ""
    node_size_mb = round(os.path.getsize(os.path.realpath(node_bin)) / (1024 * 1024), 2) if node_bin else 0.0
    pi_real = Path(os.path.realpath(PI_BIN))
    pi_pkg_root = pi_real.parent.parent  # .../pi-coding-agent
    pi_pkg_mb = int(subprocess.check_output(["du", "-sm", str(pi_pkg_root)], text=True).split()[0])
    pi_install_total_mb = int(subprocess.check_output(["du", "-smL", str(pi_pkg_root)], text=True).split()[0])

    pike_ver_str = subprocess.check_output([PIKE_BIN, "--version"], text=True).strip()
    pi_ver_str = subprocess.check_output([PI_BIN, "--version"], text=True).strip()
    node_ver_str = subprocess.check_output([node_bin, "--version"], text=True).strip() if node_bin else ""
    pike_sha = subprocess.check_output(["git", "-C", PIKE_REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
    pike_full_sha = subprocess.check_output(["git", "-C", PIKE_REPO, "rev-parse", "HEAD"], text=True).strip()
    pike_msg = subprocess.check_output(["git", "-C", PIKE_REPO, "log", "-1", "--pretty=%s"], text=True).strip()

    res: dict[str, Any] = {
        "versions": {
            "pike_commit": pike_sha,
            "pike_commit_full": pike_full_sha,
            "pike_commit_msg": pike_msg,
            "pike_version": pike_ver_str,
            "pi_version": pi_ver_str,
            "node_version": node_ver_str,
        },
        "footprint": {
            "pike_release_binary_bytes": pike_size_bytes,
            "pike_release_binary_mb": pike_size_mb,
            "node_binary_mb": node_size_mb,
            "pi_pkg_mb": pi_pkg_mb,
            "pi_install_total_mb": pi_install_total_mb,
            "pi_total_runtime_plus_install_mb": round(node_size_mb + pi_install_total_mb, 2),
        },
        "version": {
            "pike": run_micro_posix_spawn([PIKE_BIN, "--version"], OPENCODE_REPO, repeats=5),
            "pi": run_micro_posix_spawn([PI_BIN, "--version"], OPENCODE_REPO, repeats=5),
        },
        "list_models_offline": {
            "pike": run_micro_posix_spawn([PIKE_BIN, "--offline", "--list-models", "deepseek"], OPENCODE_REPO, repeats=5),
            "pi_clean": run_micro_posix_spawn(
                [PI_BIN, "--offline", "--no-extensions", "--no-mcp", "--no-skills", "--list-models", "deepseek"],
                OPENCODE_REPO, repeats=5,
            ),
            "pi_default": run_micro_posix_spawn([PI_BIN, "--offline", "--list-models", "deepseek"], OPENCODE_REPO, repeats=5),
        },
        "rpc_startup_idle": {
            "pike": measure_rpc_startup_idle("pike", OPENCODE_REPO, repeats=3),
            "pi_clean": measure_rpc_startup_idle("pi_clean", OPENCODE_REPO, repeats=3),
            "pi_default": measure_rpc_startup_idle("pi_default", OPENCODE_REPO, repeats=3),
        },
    }
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "m0_micro.json").write_text(json.dumps(res, indent=2), encoding="utf-8")
    print(json.dumps(res, indent=2), flush=True)
    return res


# ---------------------------------------------------------------------------
# X1: Multi-session Concurrency Density (10 & 20 concurrent --mode rpc)
# ---------------------------------------------------------------------------
def run_x1_batch(profile: str, count: int) -> dict[str, Any]:
    cmd = common_args(profile, mode="rpc", no_session=True)
    procs: list[subprocess.Popen[bytes]] = []
    ready_times_ms: dict[int, float] = {}
    buffers: dict[int, bytes] = {}
    t0 = time.perf_counter()
    try:
        for i in range(count):
            p = subprocess.Popen(
                cmd,
                cwd=OPENCODE_REPO,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                bufsize=0,
            )
            procs.append(p)
            buffers[p.pid] = b""
            assert p.stdin is not None
            req = json.dumps({"id": f"init-{i}", "type": "get_state"}) + "\n"
            p.stdin.write(req.encode("utf-8"))
            p.stdin.flush()

        pending = {p.stdout.fileno(): p for p in procs if p.stdout is not None}
        deadline = time.perf_counter() + 60.0
        while pending and time.perf_counter() < deadline:
            rlist, _, _ = select.select(list(pending.keys()), [], [], 0.2)
            for fd in rlist:
                p = pending[fd]
                chunk = os.read(fd, 65536)
                if not chunk:
                    del pending[fd]
                    continue
                buffers[p.pid] += chunk
                while b"\n" in buffers[p.pid]:
                    line, buffers[p.pid] = buffers[p.pid].split(b"\n", 1)
                    try:
                        evt = json.loads(line.decode("utf-8", errors="replace"))
                        if evt.get("type") == "response" and evt.get("command") == "get_state":
                            ready_times_ms[p.pid] = (time.perf_counter() - t0) * 1000.0
                            del pending[fd]
                            break
                    except json.JSONDecodeError:
                        pass

        all_ready_wall_ms = (time.perf_counter() - t0) * 1000.0
        time.sleep(0.4)

        pss_list_kb: list[int] = []
        rss_list_kb: list[int] = []
        threads_list: list[int] = []
        fds_list: list[int] = []
        cpu_ms_list: list[float] = []
        for p in procs:
            st = read_proc_status(p.pid)
            pss = read_proc_pss_kb(p.pid)
            cpu = read_proc_stat(p.pid)
            rss_list_kb.append(st.get("VmRSS", 0))
            if pss is not None:
                pss_list_kb.append(pss)
            threads_list.append(st.get("Threads", 0))
            fds_list.append(count_fds(p.pid))
            if cpu:
                cpu_ms_list.append((cpu[0] + cpu[1]) * 1000.0)
    finally:
        pids = [p.pid for p in procs]
        for p in procs:
            try:
                if p.stdin:
                    p.stdin.close()
            except Exception:
                pass
        for p in procs:
            try:
                p.wait(timeout=5)
            except Exception:
                try:
                    p.kill()
                    p.wait(timeout=3)
                except Exception:
                    pass
        time.sleep(0.2)
        survivors = [pid for pid in pids if os.path.exists(f"/proc/{pid}")]

    return {
        "profile": profile,
        "concurrency": count,
        "ready_count": len(ready_times_ms),
        "all_ready_wall_ms": round(all_ready_wall_ms, 2),
        "first_ready_ms": round(min(ready_times_ms.values()), 2) if ready_times_ms else None,
        "median_ready_ms": round(statistics.median(ready_times_ms.values()), 2) if ready_times_ms else None,
        "total_pss_mb": round(sum(pss_list_kb) / 1024.0, 2),
        "per_proc_pss_mb": round((sum(pss_list_kb) / len(pss_list_kb)) / 1024.0, 2) if pss_list_kb else None,
        "total_rss_mb": round(sum(rss_list_kb) / 1024.0, 2),
        "per_proc_rss_mb": round((sum(rss_list_kb) / len(rss_list_kb)) / 1024.0, 2) if rss_list_kb else None,
        "total_threads": sum(threads_list),
        "total_fds": sum(fds_list),
        "total_startup_cpu_ms": round(sum(cpu_ms_list), 1),
        "survivors_after_cleanup": survivors,
    }


def run_x1() -> dict[str, Any]:
    print("=== Running X1: Multi-Session Concurrency Density (10 & 20 concurrent --mode rpc) ===", flush=True)
    res: dict[str, Any] = {}
    for n in (10, 20):
        key = f"c{n}"
        res[key] = {}
        for profile in ("pike", "pi_clean"):
            print(f"  -> X1 [{profile}] x{n} ...", flush=True)
            r = run_x1_batch(profile, n)
            res[key][profile] = r
            print(
                f"     ready={r['ready_count']}/{n} wall={r['all_ready_wall_ms']}ms "
                f"total_pss={r['total_pss_mb']}MB ({r['per_proc_pss_mb']}MB/proc) "
                f"total_rss={r['total_rss_mb']}MB threads={r['total_threads']} fds={r['total_fds']} "
                f"survivors={len(r['survivors_after_cleanup'])}",
                flush=True,
            )
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "x1_concurrency.json").write_text(json.dumps(res, indent=2), encoding="utf-8")
    return res


# ---------------------------------------------------------------------------
# X2: bash blocking mid-run abort & PGID cleanup
# ---------------------------------------------------------------------------
def run_x2_single(profile: str, trial: int) -> dict[str, Any]:
    marker = f"x2-{profile}-{trial}-{uuid.uuid4().hex[:8]}"
    cmd = common_args(profile, mode="rpc", no_session=True)
    env = dict(os.environ)
    env["PIKE_X2_MARKER"] = marker

    proc = subprocess.Popen(
        cmd,
        cwd=OPENCODE_REPO,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        bufsize=0,
    )
    assert proc.stdin and proc.stdout

    buf = b""

    def read_until(predicate, timeout_s: float) -> tuple[bool, list[dict[str, Any]]]:
        nonlocal buf
        evts: list[dict[str, Any]] = []
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            r, _, _ = select.select([proc.stdout], [], [], 0.05)
            if r:
                chunk = os.read(proc.stdout.fileno(), 65536)
                if not chunk:
                    return False, evts
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    try:
                        evt = json.loads(line.decode("utf-8", errors="replace"))
                        evts.append(evt)
                        if predicate(evt):
                            return True, evts
                    except json.JSONDecodeError:
                        pass
            elif proc.poll() is not None:
                return False, evts
        return False, evts

    leftovers_after_exit: list[dict[str, Any]] = []
    try:
        proc.stdin.write((json.dumps({"id": "s0", "type": "get_state"}) + "\n").encode())
        proc.stdin.flush()
        ok_init, _ = read_until(lambda e: e.get("type") == "response" and e.get("id") == "s0", 15.0)

        bash_cmd = (
            "sh -c '"
            "sleep 120 & p1=$!; "
            "(sleep 120 &) ; "
            "echo \"READY:$p1:$$\"; "
            "wait'"
        )
        proc.stdin.write((json.dumps({"id": "b1", "type": "bash", "command": bash_cmd}) + "\n").encode())
        proc.stdin.flush()

        ready_delta = ""
        ok_ready, ready_evts = read_until(
            lambda e: e.get("type") == "bash_execution_update" and "READY:" in (e.get("delta") or ""),
            10.0,
        )
        for e in ready_evts:
            if e.get("type") == "bash_execution_update":
                ready_delta += e.get("delta", "")

        time.sleep(0.08)
        before_procs = [
            p for p in find_procs_with_env_marker("PIKE_X2_MARKER", marker)
            if p["pid"] != proc.pid
        ]

        t_abort = time.perf_counter()
        proc.stdin.write((json.dumps({"id": "a1", "type": "abort_bash"}) + "\n").encode())
        proc.stdin.flush()

        abort_ack_ms: float | None = None
        bash_abort_ms: float | None = None
        bash_cancelled: bool | None = None
        deadline = time.perf_counter() + 10.0
        while time.perf_counter() < deadline and (abort_ack_ms is None or bash_abort_ms is None):
            r, _, _ = select.select([proc.stdout], [], [], 0.02)
            if r:
                chunk = os.read(proc.stdout.fileno(), 65536)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    try:
                        evt = json.loads(line.decode("utf-8", errors="replace"))
                    except json.JSONDecodeError:
                        continue
                    now_ms = (time.perf_counter() - t_abort) * 1000.0
                    if evt.get("type") == "response" and evt.get("id") == "a1":
                        abort_ack_ms = now_ms
                    elif evt.get("type") == "response" and evt.get("id") == "b1":
                        bash_abort_ms = now_ms
                        data = evt.get("data") or {}
                        bash_cancelled = bool(data.get("cancelled"))

        leftovers_immediate = [
            p for p in find_procs_with_env_marker("PIKE_X2_MARKER", marker)
            if p["pid"] != proc.pid
        ]
        time.sleep(0.3)
        leftovers_after_300ms = [
            p for p in find_procs_with_env_marker("PIKE_X2_MARKER", marker)
            if p["pid"] != proc.pid
        ]
    finally:
        try:
            proc.stdin.close()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
            proc.wait()
        time.sleep(0.1)
        leftovers_after_exit = [
            p for p in find_procs_with_env_marker("PIKE_X2_MARKER", marker)
        ]
        for leaked in leftovers_after_exit:
            try:
                os.kill(leaked["pid"], signal.SIGKILL)
            except OSError:
                pass

    return {
        "trial": trial,
        "ok_init": ok_init,
        "ok_ready": ok_ready,
        "ready_line": ready_delta.strip(),
        "descendants_before_abort": before_procs,
        "abort_ack_ms": round(abort_ack_ms, 2) if abort_ack_ms is not None else None,
        "bash_abort_ms": round(bash_abort_ms, 2) if bash_abort_ms is not None else None,
        "bash_cancelled": bash_cancelled,
        "leftovers_immediate": leftovers_immediate,
        "leftovers_after_300ms": leftovers_after_300ms,
        "leftovers_after_exit": leftovers_after_exit,
    }


def run_x2() -> dict[str, Any]:
    print("=== Running X2: Blocking bash abort & PGID Process Tree Cleanup ===", flush=True)
    res: dict[str, Any] = {}
    for profile in ("pike", "pi_clean"):
        trials = []
        for t in range(1, 4):
            tr = run_x2_single(profile, t)
            trials.append(tr)
            print(
                f"  -> X2 [{profile}] #{t}: before={len(tr['descendants_before_abort'])} "
                f"abort_ack={tr['abort_ack_ms']}ms bash_abort={tr['bash_abort_ms']}ms "
                f"cancelled={tr['bash_cancelled']} "
                f"left_imm={len(tr['leftovers_immediate'])} left_300ms={len(tr['leftovers_after_300ms'])} "
                f"left_exit={len(tr['leftovers_after_exit'])}",
                flush=True,
            )
        aborts = [x["bash_abort_ms"] for x in trials if x["bash_abort_ms"] is not None]
        acks = [x["abort_ack_ms"] for x in trials if x["abort_ack_ms"] is not None]
        res[profile] = {
            "trials": trials,
            "abort_ack_ms_median": round(statistics.median(acks), 2) if acks else None,
            "bash_abort_ms_median": round(statistics.median(aborts), 2) if aborts else None,
            "all_cancelled": all(x["bash_cancelled"] is True for x in trials),
            "total_leftovers_after_300ms": sum(len(x["leftovers_after_300ms"]) for x in trials),
            "total_leftovers_after_exit": sum(len(x["leftovers_after_exit"]) for x in trials),
        }
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "x2_bash_abort.json").write_text(json.dumps(res, indent=2), encoding="utf-8")
    return res


# ---------------------------------------------------------------------------
# S1: Cross-Session First-Turn Cache Reuse + Bounded Code Q&A (3 consecutive sessions)
# ---------------------------------------------------------------------------
S1_PROMPTS = [
    (
        "q1_codemode",
        "Read `packages/core/src/codemode/input-blocks.ts` and `packages/core/src/codemode/tool.ts` only "
        "(do not search the rest of the repo). Explain concisely in <= 250 words how raw text input blocks are "
        "parsed, validated, and passed into codemode execution, citing exact exported symbol names and line numbers. "
        "Do not modify any files.",
    ),
    (
        "q2_path",
        "Read `packages/util/src/path.ts` only (do not search the rest of the repo). "
        "Explain concisely in <= 200 words how `isLineRangeHash`, `parsePathLineSuffix`, and `comparablePathKey` work, "
        "citing exact symbol names, line numbers, and edge-case rules (Windows drive letters, UNC paths, max line limits). "
        "Do not modify any files.",
    ),
    (
        "q3_retry_abort",
        "Read `packages/util/src/retry.ts` and `packages/util/src/abort.ts` only (do not search the rest of the repo). "
        "Explain concisely in <= 200 words how retry scheduling, backoff calculation, and abort handling work, "
        "citing exact exported symbol names and line numbers. Do not modify any files.",
    ),
]


def run_s1() -> dict[str, Any]:
    print("=== Running S1: Cross-Session T01 Cache Reuse + Bounded Code Q&A (3 sessions x 3 profiles) ===", flush=True)
    results: dict[str, Any] = {}
    for profile in ("pike", "pi_clean", "pi_default"):
        sessions: list[dict[str, Any]] = []
        for idx, (tag, prompt) in enumerate(S1_PROMPTS, start=1):
            sid = f"s1_{idx}_{tag}"
            print(f"  -> S1 [{profile}] session {idx}/3 ({tag}) ...", flush=True)
            r = run_print_scenario(sid, profile, prompt, OPENCODE_REPO, timeout_s=180)
            tok = r["agent"]["tokens"]
            t01 = r["agent"]["per_turn_usage"][0] if r["agent"]["per_turn_usage"] else {}
            r["t01"] = t01
            sessions.append(r)
            print(
                f"     done in {r['wall_s']}s | turns={r['agent']['turns']} tools={r['agent']['tool_calls_by_name']} "
                f"T01_hit={tok['t01_cache_hit_pct']}% (in={t01.get('input', 0)} cr={t01.get('cacheRead', 0)}) "
                f"tot_in={tok['input']} cr={tok['cache_read']} hit={tok['cache_hit_pct']}% "
                f"ttft={r['agent']['ttft_ms']}ms rss={r['proc']['self_peak_rss_mb']}MB "
                f"pss={r['proc']['self_peak_pss_mb']}MB cpu={r['proc']['self_cpu_ms']}ms",
                flush=True,
            )
        warm_t01_hits = [s["agent"]["tokens"]["t01_cache_hit_pct"] for s in sessions[1:]]
        results[profile] = {
            "sessions": sessions,
            "aggregate": {
                "cold_t01_cache_hit_pct": sessions[0]["agent"]["tokens"]["t01_cache_hit_pct"],
                "warm_t01_cache_hit_pct_avg": round(statistics.mean(warm_t01_hits), 1) if warm_t01_hits else 0.0,
                "warm_t01_cache_hit_pct_all": warm_t01_hits,
                "total_turns": sum(s["agent"]["turns"] for s in sessions),
                "total_tool_calls": sum(s["agent"]["total_tool_calls"] for s in sessions),
                "total_uncached_input": sum(s["agent"]["tokens"]["input"] for s in sessions),
                "total_cache_read": sum(s["agent"]["tokens"]["cache_read"] for s in sessions),
                "total_output": sum(s["agent"]["tokens"]["output"] for s in sessions),
                "overall_cache_hit_pct": round(
                    sum(s["agent"]["tokens"]["cache_read"] for s in sessions)
                    / max(1, sum(s["agent"]["tokens"]["input"] + s["agent"]["tokens"]["cache_read"] for s in sessions))
                    * 100.0,
                    1,
                ),
                "avg_ttft_ms": round(
                    statistics.mean([s["agent"]["ttft_ms"] for s in sessions if s["agent"]["ttft_ms"] is not None]),
                    1,
                ),
                "total_wall_s": round(sum(s["wall_s"] for s in sessions), 2),
                "peak_rss_mb": max(s["proc"]["self_peak_rss_mb"] for s in sessions),
                "peak_pss_mb": max((s["proc"]["self_peak_pss_mb"] or 0.0) for s in sessions),
                "total_self_cpu_ms": round(sum(s["proc"]["self_cpu_ms"] for s in sessions), 1),
                "in_session_collapses": sum(s["agent"]["tokens"]["in_session_cache_collapses"] for s in sessions),
            },
        }
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "s1_cache_qa.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    return results


# ---------------------------------------------------------------------------
# S2: Isolated Worktree Feature Implementation + Unit Tests + Hidden Evaluator
# ---------------------------------------------------------------------------
HIDDEN_EVAL_TS = r'''
import { describe, expect, test } from "bun:test"
import { duration, parseDuration } from "./duration"

describe("hidden evaluator for parseDuration", () => {
  test("valid single units", () => {
    expect(parseDuration("0ms")).toBe(0)
    expect(parseDuration("850ms")).toBe(850)
    expect(parseDuration("12.4s")).toBe(12400)
    expect(parseDuration("0s")).toBe(0)
    expect(parseDuration("3m")).toBe(180000)
    expect(parseDuration("2h")).toBe(7200000)
    expect(parseDuration("1d")).toBe(86400000)
  })
  test("valid compound units and whitespace", () => {
    expect(parseDuration("3m 5s")).toBe(185000)
    expect(parseDuration("2h 10m")).toBe(7800000)
    expect(parseDuration("1d 4h")).toBe(100800000)
    expect(parseDuration("1d 2h 3m 4s")).toBe(86400000 + 7200000 + 180000 + 4000)
    expect(parseDuration("  850ms  ")).toBe(850)
    expect(parseDuration("  3m   5s ")).toBe(185000)
  })
  test("round-trip with duration()", () => {
    for (const ms of [0, 50, 999, 1000, 12400, 60000, 185000, 7800000, 100800000]) {
      expect(parseDuration(duration(ms))).toBe(ms)
    }
  })
  test("rejects invalid inputs", () => {
    for (const bad of [
      "", "   ", "-5s", "-100ms", "5s 2m", "1s 2s", "abc", "10x",
      "NaNs", "Infinitys", "10", "s", "1d 1d", "1.2.3s", "1ms 2s", "+5s"
    ]) {
      expect(parseDuration(bad)).toBeUndefined()
    }
  })
})
'''


def run_s2() -> dict[str, Any]:
    print("=== Running S2: Worktree Feature Impl (parseDuration) + Unit Tests + Hidden Eval ===", flush=True)
    prompt = (
        "In `packages/util/src/duration.ts`, implement and export `parseDuration(input: string): number | undefined` "
        "that parses compact duration strings matching `duration()`'s units (`d`, `h`, `m`, `s`, `ms`): "
        "support single or space-separated compound units in strictly descending unit order "
        "(e.g. `850ms`, `12.4s`, `3m 5s`, `2h 10m`, `1d 4h`, `1d 2h 3m 4s`), "
        "trim leading/trailing whitespace, return milliseconds as a finite non-negative number, and return `undefined` "
        "for empty, negative, leading-plus, malformed, NaN/Infinity, duplicate-unit, or out-of-order inputs. "
        "Also create `packages/util/src/duration.test.ts` with thorough tests covering both `duration()` and `parseDuration()` "
        "(including round-trips and invalid inputs). "
        "Verify ONLY by running `cd packages/util && bun test src/duration.test.ts`. "
        "Do NOT run `bun test` from the repo root (root `bunfig.toml` blocks it), and do NOT run `tsc`, `oxlint`, or `bun install` (there is no `node_modules`)."
    )
    wts = setup_worktrees("s2")
    results: dict[str, Any] = {}
    try:
        for profile in ("pike", "pi_clean"):
            wt = wts[profile]
            print(f"  -> S2 [{profile}] in {wt} ...", flush=True)
            r = run_print_scenario("s2_feature", profile, prompt, wt, timeout_s=240)

            diff_stat = subprocess.run(["git", "-C", wt, "status", "--short"], capture_output=True, text=True).stdout
            diff_full = subprocess.run(["git", "-C", wt, "diff"], capture_output=True, text=True).stdout
            (OUT_DIR / f"s2_{profile}.diff").write_text(diff_full, encoding="utf-8")
            dur_file = Path(wt) / "packages/util/src/duration.ts"
            test_file = Path(wt) / "packages/util/src/duration.test.ts"
            if dur_file.exists():
                (OUT_DIR / f"s2_{profile}_duration.ts").write_text(dur_file.read_text(encoding="utf-8"), encoding="utf-8")
            if test_file.exists():
                (OUT_DIR / f"s2_{profile}_duration.test.ts").write_text(test_file.read_text(encoding="utf-8"), encoding="utf-8")

            pkg_util_dir = str(Path(wt) / "packages/util")
            own_test = subprocess.run(
                ["bun", "test", "src/duration.test.ts"],
                cwd=pkg_util_dir, capture_output=True, text=True,
            )
            eval_path = Path(wt) / "packages/util/src/_hidden_eval.test.ts"
            eval_path.write_text(HIDDEN_EVAL_TS, encoding="utf-8")
            hidden_test = subprocess.run(
                ["bun", "test", "src/_hidden_eval.test.ts"],
                cwd=pkg_util_dir, capture_output=True, text=True,
            )
            eval_path.unlink(missing_ok=True)

            r["verification"] = {
                "git_status": diff_stat.strip(),
                "own_test_rc": own_test.returncode,
                "own_test_summary": (own_test.stdout + "\n" + own_test.stderr).strip()[-600:],
                "hidden_eval_rc": hidden_test.returncode,
                "hidden_eval_summary": (hidden_test.stdout + "\n" + hidden_test.stderr).strip()[-600:],
            }
            results[profile] = r
            tok = r["agent"]["tokens"]
            print(
                f"     done in {r['wall_s']}s | turns={r['agent']['turns']} tools={r['agent']['tool_calls_by_name']} "
                f"own_rc={own_test.returncode} hidden_rc={hidden_test.returncode} "
                f"T01_hit={tok['t01_cache_hit_pct']}% hit={tok['cache_hit_pct']}% collapses={tok['in_session_cache_collapses']} "
                f"rss={r['proc']['self_peak_rss_mb']}MB pss={r['proc']['self_peak_pss_mb']}MB cpu={r['proc']['self_cpu_ms']}ms",
                flush=True,
            )
    finally:
        cleanup_worktrees(wts)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "s2_feature.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    return results


# ---------------------------------------------------------------------------
# S3: Single-Process --mode rpc 3-Turn Continuous Dev Session
# ---------------------------------------------------------------------------
def run_s3() -> dict[str, Any]:
    print("=== Running S3: Multi-Turn Interactive Dev Session (--mode rpc, 3 turns) ===", flush=True)
    prompts = [
        (
            "Inspect only `packages/util/src/path.ts` (specifically `isLineRangeHash` and `parsePathLineSuffix`) "
            "and `packages/util/src/path.test.ts`. In <= 150 words, summarize what those two functions do and what test coverage is missing. "
            "Do not read other files or run shell searches; do not edit any files yet."
        ),
        (
            "Now add focused unit tests for `isLineRangeHash` and `parsePathLineSuffix` to `packages/util/src/path.test.ts`, "
            "covering hash line/column ranges, colon line/column ranges, reversed ranges, zero/over-limit line numbers, "
            "Windows drive-letter paths (like `C:\\foo\\bar.ts:10-20` and bare `C:10`), and plain paths without suffixes. "
            "Verify ONLY by running `cd packages/util && bun test src/path.test.ts` "
            "(do NOT run `tsc`, `oxlint`, `bun install`, or repo-root `bun test`)."
        ),
        (
            "Run `git diff --stat packages/util/src/path.test.ts` and give a concise final summary (<= 80 words) of the tests added and pass count."
        ),
    ]
    wts = setup_worktrees("s3")
    results: dict[str, Any] = {}
    try:
        for profile in ("pike", "pi_clean"):
            wt = wts[profile]
            print(f"  -> S3 RPC [{profile}] in {wt} ...", flush=True)
            r = run_rpc_multiturn_scenario("s3_rpc", profile, prompts, wt, timeout_per_turn_s=180)
            diff_full = subprocess.run(
                ["git", "-C", wt, "diff", "packages/util/src/path.test.ts"],
                capture_output=True, text=True,
            ).stdout
            (OUT_DIR / f"s3_{profile}.diff").write_text(diff_full, encoding="utf-8")
            bun_verify = subprocess.run(
                ["bun", "test", "src/path.test.ts"],
                cwd=str(Path(wt) / "packages/util"), capture_output=True, text=True,
            )
            r["verification"] = {
                "diff_lines": len(diff_full.splitlines()),
                "bun_test_rc": bun_verify.returncode,
                "bun_test_tail": (bun_verify.stdout + "\n" + bun_verify.stderr).strip()[-500:],
            }
            results[profile] = r
            tok = r["overall_agent"]["tokens"]
            print(
                f"     done in {r['total_wall_s']}s | turns={r['overall_agent']['turns']} "
                f"T01_hit={tok['t01_cache_hit_pct']}% steady_hit={tok['steady_cache_hit_pct']}% "
                f"hit={tok['cache_hit_pct']}% collapses={tok['in_session_cache_collapses']} "
                f"rss={r['proc']['self_peak_rss_mb']}MB pss={r['proc']['self_peak_pss_mb']}MB "
                f"cpu={r['proc']['self_cpu_ms']}ms bun_rc={bun_verify.returncode} "
                f"idle_rss={[c['rss_mb'] for c in r['idle_checkpoints']]}",
                flush=True,
            )
    finally:
        cleanup_worktrees(wts)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "s3_rpc.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    return results


def build_summary() -> dict[str, Any]:
    summary: dict[str, Any] = {}
    for key, fname in (
        ("m0", "m0_micro.json"),
        ("x1", "x1_concurrency.json"),
        ("x2", "x2_bash_abort.json"),
        ("s1", "s1_cache_qa.json"),
        ("s2", "s2_feature.json"),
        ("s3", "s3_rpc.json"),
    ):
        p = OUT_DIR / fname
        if p.exists():
            summary[key] = json.loads(p.read_text(encoding="utf-8"))
    (OUT_DIR / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return summary


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "core", work_repo=True)
    parser.add_argument(
        "--scenario", choices=["offline", "m0", "x1", "x2", "s1", "s2", "s3", "all"],
        default="offline", help="offline=m0,x1,x2; s1-s3 require a configured online provider",
    )
    return parser.parse_args(argv)


def seed_offline_agent_configs(tmp_root: Path) -> None:
    """Seed isolated agent directories with an offline loopback provider for m0/x1/x2."""
    os.environ.setdefault("BENCH_API_KEY", "bench-dummy")
    pike_cfg = {
        "default_model": f"{PROVIDER}/{MODEL}",
        "providers": {
            PROVIDER: {
                "protocol": "openai_chat_completions",
                "base_url": "http://127.0.0.1:1/v1",
                "api_key_env": "BENCH_API_KEY",
                "models": [
                    {
                        "id": MODEL,
                        "name": MODEL,
                        "context_window": 128000,
                        "max_output_tokens": 16384,
                        "input_modalities": ["text"],
                        "reasoning_levels": ["low", "medium", "high"],
                    }
                ],
            }
        },
    }
    (tmp_root / "pike-agent" / "config.json").write_text(
        json.dumps(pike_cfg, indent=2), encoding="utf-8"
    )
    pi_models = {
        "providers": {
            PROVIDER: {
                "baseUrl": "http://127.0.0.1:1/v1",
                "api": "openai-completions",
                "apiKey": "BENCH_API_KEY",
                "models": [
                    {
                        "id": MODEL,
                        "name": MODEL,
                        "reasoning": True,
                        "input": ["text"],
                        "contextWindow": 128000,
                        "maxTokens": 16384,
                    }
                ],
            }
        }
    }
    for name in ("pi-clean-agent", "pi-default-agent"):
        (tmp_root / name / "models.json").write_text(
            json.dumps(pi_models, indent=2), encoding="utf-8"
        )


def main(argv=None) -> None:
    global TMP_ROOT, WORKTREE_PREFIX
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args, work_repo=True)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-core-")
    TMP_ROOT.mkdir(parents=True, exist_ok=True)
    for name in ("pike-agent", "pi-clean-agent", "pi-default-agent"):
        (TMP_ROOT / name).mkdir(exist_ok=True)
    isolate_home(TMP_ROOT)
    if args.scenario in ("offline", "m0", "x1", "x2"):
        seed_offline_agent_configs(TMP_ROOT)
    WORKTREE_PREFIX = str(TMP_ROOT / "worktree")
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    try:
        which = args.scenario
        if which in ("m0", "offline", "all"):
            run_m0()
        if which in ("x1", "offline", "all"):
            run_x1()
        if which in ("x2", "offline", "all"):
            run_x2()
        if which in ("s1", "all"):
            run_s1()
        if which in ("s2", "all"):
            run_s2()
        if which in ("s3", "all"):
            run_s3()
        build_summary()
    finally:
        shutil.rmtree(TMP_ROOT, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
