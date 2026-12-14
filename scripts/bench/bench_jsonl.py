#!/usr/bin/env python3
"""Offline Real-Session JSONL Cold-Load Benchmark (v4):
Pike Release vs Pi Clean on 3 real production sessions (20.3 MB / 45.8 MB / 138.9 MB).

Strictly read-only on original files:
- Copies each sample into a fresh /tmp/pike-bench-jsonl-* directory before inspection or benchmarking.
- Verifies SHA-256 & byte size of each working copy before/after every run.
- Deletes the isolated temporary directory unconditionally in `finally`.
- Emits ONLY aggregate structural metadata & performance metrics (zero private content).
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import select
import shutil
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

try:
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import (
        convert_pi_v3_jsonl_to_pike_v4,
        extract_pike_history_messages,
        interactive_headless_mode,
        is_host_snapshot_event,
        is_pike_profile,
        make_get_history_request,
        make_init_request,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_jsonl.py
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import (
        convert_pi_v3_jsonl_to_pike_v4,
        extract_pike_history_messages,
        interactive_headless_mode,
        is_host_snapshot_event,
        is_pike_profile,
        make_get_history_request,
        make_init_request,
    )

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PIKE_REPO = str(REPO_ROOT)
PI_BIN = shutil.which("pi") or "pi"
OUT_DIR = REPO_ROOT / "build" / "bench" / "jsonl"
TMP_ROOT = None
SAMPLES: list[dict[str, str]] = []

CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def read_proc_status(pid: int) -> dict[str, int]:
    info: dict[str, int] = {}
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith(
                    (
                        "VmRSS:",
                        "VmHWM:",
                        "VmSize:",
                        "Threads:",
                        "voluntary_ctxt_switches:",
                        "nonvoluntary_ctxt_switches:",
                    )
                ):
                    parts = line.split()
                    info[parts[0].rstrip(":")] = int(parts[1])
    except OSError:
        pass
    return info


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
        fields = data[rparen + 2 :].split()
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


class FastProcSampler:
    """Lightweight 5ms proc sampler avoiding full /proc scans for crisp Peak PSS."""

    def __init__(self, pid: int, interval_s: float = 0.005):
        self.pid = pid
        self.interval_s = interval_s
        self.stop_event = threading.Event()
        self.rss_samples_kb: list[int] = []
        self.pss_samples_kb: list[int] = []
        self.max_hwm_kb = 0
        self.max_threads = 0
        self.max_fds = 0
        self.last_stat: tuple[float, float, float, float] | None = None
        self.last_status: dict[str, int] = {}
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._sample_once()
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

        self.rss_samples_kb.append(rss)
        if pss is not None:
            self.pss_samples_kb.append(pss)
        self.max_hwm_kb = max(self.max_hwm_kb, hwm, rss)
        self.max_threads = max(self.max_threads, threads)
        self.max_fds = max(self.max_fds, fds)

    def _run(self) -> None:
        while not self.stop_event.is_set():
            self._sample_once()
            self.stop_event.wait(self.interval_s)

    def summary(self) -> dict[str, Any]:
        utime, stime, cutime, cstime = self.last_stat or (0.0, 0.0, 0.0, 0.0)
        peak_pss = max(self.pss_samples_kb) if self.pss_samples_kb else None
        return {
            "peak_rss_mb": round(self.max_hwm_kb / 1024.0, 2),
            "peak_pss_mb": round(peak_pss / 1024.0, 2) if peak_pss is not None else None,
            "self_cpu_ms": round((utime + stime) * 1000.0, 1),
            "child_cpu_ms": round((cutime + cstime) * 1000.0, 1),
            "max_threads": self.max_threads,
            "max_fds": self.max_fds,
            "samples": len(self.rss_samples_kb),
        }


def percentile(sorted_vals: list[int], q: float) -> int:
    if not sorted_vals:
        return 0
    idx = min(len(sorted_vals) - 1, max(0, int(round((len(sorted_vals) - 1) * q))))
    return sorted_vals[idx]


def analyze_session_metadata(copy_path: Path) -> dict[str, Any]:
    """Compute strictly aggregate structural statistics (zero private content)."""
    exact_bytes = copy_path.stat().st_size
    total_lines = 0
    non_empty_lines = 0
    invalid_json_lines = 0
    session_version: Any = None

    type_counts: collections.Counter[str] = collections.Counter()
    msg_role_counts: collections.Counter[str] = collections.Counter()
    content_block_counts: collections.Counter[str] = collections.Counter()
    image_block_count = 0
    image_data_total_bytes = 0
    base64_data_uri_lines = 0
    lines_gt_100kb = 0
    lines_gt_1mb = 0
    line_sizes: list[int] = []
    top_lines: list[dict[str, Any]] = []

    nodes: dict[str, dict[str, Any]] = {}
    children: dict[str, list[str]] = collections.defaultdict(list)
    last_entry_id: str | None = None

    with open(copy_path, "rb") as f:
        for line_no, raw_line in enumerate(f, start=1):
            total_lines += 1
            stripped = raw_line.rstrip(b"\r\n")
            if not stripped:
                continue
            non_empty_lines += 1
            nbytes = len(stripped)
            line_sizes.append(nbytes)
            if nbytes > 100_000:
                lines_gt_100kb += 1
            if nbytes > 1_000_000:
                lines_gt_1mb += 1
            if b"data:image/" in stripped:
                base64_data_uri_lines += 1

            try:
                obj = json.loads(stripped)
            except json.JSONDecodeError:
                invalid_json_lines += 1
                continue

            if not isinstance(obj, dict):
                type_counts["<non-object>"] += 1
                continue

            etype = str(obj.get("type", "<missing>"))
            type_counts[etype] += 1
            if etype == "session" and session_version is None:
                session_version = obj.get("version")

            role: str | None = None
            tool_name: str | None = None
            has_image = False
            block_types_here: set[str] = set()

            if etype == "message":
                msg = obj.get("message")
                if isinstance(msg, dict):
                    role = str(msg.get("role", "<missing>"))
                    msg_role_counts[role] += 1
                    if isinstance(msg.get("toolName"), str):
                        tool_name = msg["toolName"]
                    content = msg.get("content")
                    if isinstance(content, list):
                        for blk in content:
                            if isinstance(blk, dict):
                                btype = str(blk.get("type", "<missing>"))
                                content_block_counts[btype] += 1
                                block_types_here.add(btype)
                                if btype == "image":
                                    has_image = True
                                    image_block_count += 1
                                    data_val = blk.get("data")
                                    if isinstance(data_val, str):
                                        image_data_total_bytes += len(data_val)
                    elif isinstance(content, str):
                        content_block_counts["<string_content>"] += 1
                        block_types_here.add("<string_content>")

            eid = obj.get("id")
            if isinstance(eid, str) and etype != "session":
                pid = obj.get("parentId")
                pid_str = pid if isinstance(pid, str) else None
                nodes[eid] = {
                    "type": etype,
                    "role": role,
                    "parentId": pid_str,
                    "firstKeptEntryId": obj.get("firstKeptEntryId") if etype == "compaction" else None,
                    "display": obj.get("display") if etype == "custom_message" else None,
                }
                if pid_str is not None:
                    children[pid_str].append(eid)
                last_entry_id = eid

            if len(top_lines) < 5 or nbytes > top_lines[-1]["bytes"]:
                top_lines.append(
                    {
                        "line_no": line_no,
                        "bytes": nbytes,
                        "mb": round(nbytes / (1024 * 1024), 3),
                        "type": etype,
                        "role": role,
                        "tool_name": tool_name,
                        "has_image": has_image,
                        "content_block_types": sorted(block_types_here),
                    }
                )
                top_lines.sort(key=lambda x: -x["bytes"])
                if len(top_lines) > 5:
                    top_lines.pop()

    # Walk active lineage from last_entry_id back to root
    active_path: list[str] = []
    cur = last_entry_id
    seen: set[str] = set()
    while cur is not None and cur in nodes and cur not in seen:
        seen.add(cur)
        active_path.append(cur)
        cur = nodes[cur]["parentId"]
    active_path.reverse()

    active_type_counts: collections.Counter[str] = collections.Counter()
    active_role_counts: collections.Counter[str] = collections.Counter()
    compaction_indices: list[int] = []
    for idx, eid in enumerate(active_path):
        nd = nodes[eid]
        active_type_counts[nd["type"]] += 1
        if nd["role"] is not None:
            active_role_counts[nd["role"]] += 1
        if nd["type"] == "compaction":
            compaction_indices.append(idx)

    # Simulate Pi buildSessionContext() message count on active branch
    pi_context_msg_count = 0
    pi_context_role_counts: collections.Counter[str] = collections.Counter()
    if compaction_indices:
        last_comp_idx = compaction_indices[-1]
        comp_node = nodes[active_path[last_comp_idx]]
        first_kept_id = comp_node.get("firstKeptEntryId")
        pi_context_msg_count += 1
        pi_context_role_counts["compactionSummary"] += 1
        start_kept_idx = None
        if isinstance(first_kept_id, str):
            for i in range(last_comp_idx):
                if active_path[i] == first_kept_id:
                    start_kept_idx = i
                    break
        if start_kept_idx is not None:
            for i in range(start_kept_idx, last_comp_idx):
                nd = nodes[active_path[i]]
                if nd["type"] == "message":
                    pi_context_msg_count += 1
                    pi_context_role_counts[nd["role"] or "<missing>"] += 1
                elif nd["type"] == "branch_summary":
                    pi_context_msg_count += 1
                    pi_context_role_counts["branchSummary"] += 1
                elif nd["type"] == "custom_message":
                    pi_context_msg_count += 1
                    pi_context_role_counts["custom"] += 1
        for i in range(last_comp_idx + 1, len(active_path)):
            nd = nodes[active_path[i]]
            if nd["type"] == "message":
                pi_context_msg_count += 1
                pi_context_role_counts[nd["role"] or "<missing>"] += 1
            elif nd["type"] == "branch_summary":
                pi_context_msg_count += 1
                pi_context_role_counts["branchSummary"] += 1
            elif nd["type"] == "custom_message":
                pi_context_msg_count += 1
                pi_context_role_counts["custom"] += 1
    else:
        for eid in active_path:
            nd = nodes[eid]
            if nd["type"] == "message":
                pi_context_msg_count += 1
                pi_context_role_counts[nd["role"] or "<missing>"] += 1
            elif nd["type"] == "branch_summary":
                pi_context_msg_count += 1
                pi_context_role_counts["branchSummary"] += 1
            elif nd["type"] == "custom_message":
                pi_context_msg_count += 1
                pi_context_role_counts["custom"] += 1

    branch_points = sum(1 for ch in children.values() if len(ch) > 1)
    leaf_count = sum(1 for eid in nodes if eid not in children)
    line_sizes.sort()

    return {
        "exact_bytes": exact_bytes,
        "size_mb_decimal": round(exact_bytes / 1_000_000.0, 2),
        "size_mib": round(exact_bytes / (1024 * 1024), 2),
        "total_lines": total_lines,
        "non_empty_lines": non_empty_lines,
        "invalid_json_lines": invalid_json_lines,
        "session_version": session_version,
        "type_counts": dict(sorted(type_counts.items())),
        "message_role_counts": dict(sorted(msg_role_counts.items())),
        "content_block_type_counts": dict(sorted(content_block_counts.items())),
        "image_block_count": image_block_count,
        "image_data_total_bytes": image_data_total_bytes,
        "image_data_total_mb": round(image_data_total_bytes / (1024 * 1024), 2),
        "base64_data_uri_lines": base64_data_uri_lines,
        "line_bytes_p50": percentile(line_sizes, 0.50),
        "line_bytes_p95": percentile(line_sizes, 0.95),
        "line_bytes_p99": percentile(line_sizes, 0.99),
        "max_line_bytes": line_sizes[-1] if line_sizes else 0,
        "max_line_mb": round((line_sizes[-1] if line_sizes else 0) / (1024 * 1024), 3),
        "lines_gt_100kb": lines_gt_100kb,
        "lines_gt_1mb": lines_gt_1mb,
        "top5_lines": top_lines,
        "tree": {
            "entries_with_id": len(nodes),
            "branch_points": branch_points,
            "leaf_count": leaf_count,
            "active_branch_entries": len(active_path),
            "active_branch_type_counts": dict(sorted(active_type_counts.items())),
            "active_branch_message_role_counts": dict(sorted(active_role_counts.items())),
            "active_branch_message_total": sum(active_role_counts.values()),
            "active_branch_compactions": len(compaction_indices),
            "pi_context_expected_messages": pi_context_msg_count,
            "pi_context_expected_roles": dict(sorted(pi_context_role_counts.items())),
        },
    }


def build_cmd(profile: str, session_path: Path) -> list[str]:
    mode = interactive_headless_mode(profile)
    if profile == "pike":
        return [
            PIKE_BIN,
            "--agent-dir",
            str(TMP_ROOT / "pike-agent"),
            "--no-context-files",
            "--no-approve",
            "--mode",
            mode,
            "--session",
            str(session_path),
            "--offline",
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
        ]
    if profile == "pi_clean":
        return [
            PI_BIN,
            "--agent-dir",
            str(TMP_ROOT / "pi-agent"),
            "--no-context-files",
            "--mode",
            mode,
            "--session",
            str(session_path),
            "--offline",
            "--no-extensions",
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
        ]
    raise ValueError(f"Unknown profile: {profile}")


def sanitize_stderr(stderr_txt: str) -> dict[str, Any]:
    lines = [ln.strip() for ln in stderr_txt.splitlines() if ln.strip()]
    unique_lines: list[str] = []
    seen: set[str] = set()
    for ln in lines:
        short = ln[:200]
        if short not in seen:
            seen.add(short)
            unique_lines.append(short)
        if len(unique_lines) >= 12:
            break
    return {
        "stderr_len": len(stderr_txt),
        "stderr_line_count": len(lines),
        "unique_samples": unique_lines,
    }


def measure_one_run(
    profile: str,
    staged_copy: Path,
    staged_sha256: str,
    staged_size: int,
    work_dir: Path,
    empty_cwd: Path,
    sample_id: str,
    run_idx: int,
    timeout_s: float = 60.0,
) -> dict[str, Any]:
    work_copy = work_dir / f"run_{sample_id}_{profile}_{run_idx}.jsonl"
    shutil.copy2(staged_copy, work_copy)
    try:
        cmd = build_cmd(profile, work_copy)
        env = os.environ.copy()
        env["PI_OFFLINE"] = "1"
        env["PIKE_OFFLINE"] = "1"
        env["BENCH_API_KEY"] = "bench-key"

        t0 = time.perf_counter()
        proc = subprocess.Popen(
            cmd,
            cwd=str(empty_cwd),
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        assert proc.stdin and proc.stdout and proc.stderr

        sampler = FastProcSampler(proc.pid, interval_s=0.005)
        sampler.start()

        stderr_chunks: list[bytes] = []

        def drain_stderr() -> None:
            while True:
                chunk = proc.stderr.read(65536)
                if not chunk:
                    break
                stderr_chunks.append(chunk)

        err_thread = threading.Thread(target=drain_stderr, daemon=True)
        err_thread.start()

        pending_tail = b""

        def read_matching(predicate, start_ref: float, step_timeout: float) -> dict[str, Any]:
            nonlocal pending_tail
            deadline = time.perf_counter() + step_timeout
            parts: list[bytes] = [pending_tail] if pending_tail else []
            pending_tail = b""

            while time.perf_counter() < deadline:
                if parts and b"\n" in parts[-1]:
                    joined = b"".join(parts)
                    parts.clear()
                    while b"\n" in joined:
                        line, joined = joined.split(b"\n", 1)
                        recv_now = time.perf_counter()
                        if not line:
                            continue
                        t_p0 = time.perf_counter()
                        try:
                            obj = json.loads(line.decode("utf-8", errors="replace"))
                        except json.JSONDecodeError:
                            continue
                        parse_ms = (time.perf_counter() - t_p0) * 1000.0
                        if predicate(obj):
                            pending_tail = joined
                            return {
                                "ok": True,
                                "timed_out": False,
                                "wire_ms": (recv_now - start_ref) * 1000.0,
                                "parse_ms": parse_ms,
                                "wire_bytes": len(line),
                                "obj": obj,
                            }
                    if joined:
                        parts.append(joined)

                remaining = max(0.01, min(0.2, deadline - time.perf_counter()))
                r, _, _ = select.select([proc.stdout], [], [], remaining)
                if r:
                    chunk = os.read(proc.stdout.fileno(), 1024 * 1024)
                    if not chunk:
                        return {"ok": False, "timed_out": False, "eof": True}
                    parts.append(chunk)
                elif proc.poll() is not None:
                    while True:
                        try:
                            r2, _, _ = select.select([proc.stdout], [], [], 0.0)
                        except ValueError:
                            break
                        if not r2:
                            break
                        chunk = os.read(proc.stdout.fileno(), 1024 * 1024)
                        if not chunk:
                            break
                        parts.append(chunk)
                    if parts:
                        joined = b"".join(parts)
                        for line in joined.splitlines():
                            if not line:
                                continue
                            recv_now = time.perf_counter()
                            t_p0 = time.perf_counter()
                            try:
                                obj = json.loads(line.decode("utf-8", errors="replace"))
                            except json.JSONDecodeError:
                                continue
                            parse_ms = (time.perf_counter() - t_p0) * 1000.0
                            if predicate(obj):
                                return {
                                    "ok": True,
                                    "timed_out": False,
                                    "wire_ms": (recv_now - start_ref) * 1000.0,
                                    "parse_ms": parse_ms,
                                    "wire_bytes": len(line),
                                    "obj": obj,
                                }
                    return {"ok": False, "timed_out": False, "exited_early": True}

            return {"ok": False, "timed_out": True}

        def read_response(target_id: str, start_ref: float, step_timeout: float) -> dict[str, Any]:
            return read_matching(
                lambda o: o.get("type") == "response" and o.get("id") == target_id,
                start_ref,
                step_timeout,
            )

        # Step 1: initialize (Pike, metadata_only) / get_state (Pi)
        pike_mode = is_pike_profile(profile)
        init_req = make_init_request(profile, "s1", history_projection="metadata_only")
        proc.stdin.write((json.dumps(init_req, separators=(",", ":")) + "\n").encode("utf-8"))
        proc.stdin.flush()
        s_res = read_response("s1", t0, timeout_s)

        state_ms: float | None = None
        state_msg_count: int | None = None
        state_success: bool | None = None
        state_error: str | None = None
        if s_res.get("ok"):
            sobj = s_res["obj"]
            state_success = sobj.get("success")
            state_error = sobj.get("error")
            if pike_mode and state_success is True:
                snap_res = read_matching(is_host_snapshot_event, t0, timeout_s)
                if snap_res.get("ok"):
                    state_ms = round(snap_res["wire_ms"], 2)
                    snap = snap_res["obj"].get("snapshot") or {}
                    state_msg_count = snap.get("record_count")
                else:
                    state_success = False
                    state_error = "missing initial snapshot event"
            else:
                state_ms = round(s_res["wire_ms"], 2)
                if isinstance(sobj.get("data"), dict):
                    state_msg_count = sobj["data"].get("messageCount")

        time.sleep(0.05)
        st_loaded = read_proc_status(proc.pid)
        pss_loaded = read_proc_pss_kb(proc.pid)
        cpu_after_state = read_proc_stat(proc.pid)

        # Step 2: get_history (Pike) / get_messages (Pi)
        messages_ms: float | None = None
        messages_parse_ms: float | None = None
        messages_wire_bytes = 0
        messages_success: bool | None = None
        messages_error: str | None = None
        loaded_messages: int | None = None
        loaded_role_counts: dict[str, int] = {}
        timed_out = bool(s_res.get("timed_out"))

        if s_res.get("ok") and state_success is True and proc.poll() is None:
            t_msg0 = time.perf_counter()
            hist_req = make_get_history_request(profile, "m1")
            proc.stdin.write((json.dumps(hist_req, separators=(",", ":")) + "\n").encode("utf-8"))
            proc.stdin.flush()
            m_res = read_response("m1", t_msg0, timeout_s)
            timed_out = timed_out or bool(m_res.get("timed_out"))
            if m_res.get("ok"):
                messages_ms = round(m_res["wire_ms"], 2)
                messages_parse_ms = round(m_res["parse_ms"], 2)
                messages_wire_bytes = m_res["wire_bytes"]
                mobj = m_res["obj"]
                messages_success = mobj.get("success")
                messages_error = mobj.get("error")
                if isinstance(mobj.get("data"), dict):
                    if pike_mode:
                        snap = mobj["data"].get("snapshot")
                        if isinstance(snap, dict):
                            loaded_messages, loaded_role_counts = extract_pike_history_messages(snap)
                    else:
                        msgs = mobj["data"].get("messages")
                        if isinstance(msgs, list):
                            loaded_messages = len(msgs)
                            rc_counter: collections.Counter[str] = collections.Counter()
                            for m in msgs:
                                if isinstance(m, dict):
                                    rc_counter[str(m.get("role", "<missing>"))] += 1
                                else:
                                    rc_counter["<non-dict>"] += 1
                            loaded_role_counts = dict(sorted(rc_counter.items()))
        elif timed_out:
            proc.kill()

        cpu_final = read_proc_stat(proc.pid)
        st_final = read_proc_status(proc.pid)
        pss_final = read_proc_pss_kb(proc.pid)

        try:
            proc.stdin.close()
        except OSError:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

        wall_s = time.perf_counter() - t0
        sampler.stop()
        err_thread.join(timeout=2.0)
        proc_stats = sampler.summary()

        stderr_txt = b"".join(stderr_chunks).decode("utf-8", errors="replace")
        stderr_info = sanitize_stderr(stderr_txt)

        after_size = work_copy.stat().st_size
        after_sha = sha256_file(work_copy) if after_size == staged_size else "SIZE_CHANGED"
        file_modified = (after_size != staged_size) or (after_sha != staged_sha256)

        return {
            "run_idx": run_idx,
            "rc": proc.returncode,
            "timed_out": timed_out,
            "wall_s": round(wall_s, 3),
            "cold_load_ready_ms": state_ms,
            "get_messages_ms": messages_ms,
            "harness_json_parse_ms": messages_parse_ms,
            "state_success": state_success,
            "state_error": state_error,
            "messages_success": messages_success,
            "messages_error": messages_error,
            "state_message_count": state_msg_count,
            "loaded_messages": loaded_messages,
            "loaded_role_counts": loaded_role_counts,
            "messages_wire_bytes": messages_wire_bytes,
            "messages_wire_mb": round(messages_wire_bytes / (1024 * 1024), 2),
            "loaded_steady_rss_mb": round(st_loaded.get("VmRSS", 0) / 1024.0, 2),
            "loaded_steady_pss_mb": round(pss_loaded / 1024.0, 2) if pss_loaded is not None else None,
            "post_get_messages_rss_mb": round(st_final.get("VmRSS", 0) / 1024.0, 2),
            "post_get_messages_pss_mb": round(pss_final / 1024.0, 2) if pss_final is not None else None,
            "peak_rss_mb": proc_stats["peak_rss_mb"],
            "peak_pss_mb": proc_stats["peak_pss_mb"],
            "load_cpu_ms": round((cpu_after_state[0] + cpu_after_state[1]) * 1000.0, 1) if cpu_after_state else None,
            "total_cpu_ms": round((cpu_final[0] + cpu_final[1]) * 1000.0, 1) if cpu_final else proc_stats["self_cpu_ms"],
            "max_threads": proc_stats["max_threads"],
            "max_fds": proc_stats["max_fds"],
            "samples": proc_stats["samples"],
            "file_modified": file_modified,
            "stderr": stderr_info,
        }
    finally:
        work_copy.unlink(missing_ok=True)


def med(vals: list[float | int | None], digits: int = 2) -> float | None:
    clean = [v for v in vals if v is not None]
    if not clean:
        return None
    return round(float(statistics.median(clean)), digits)


def get_env_info() -> dict[str, Any]:
    pike_ver = subprocess.check_output([PIKE_BIN, "--version"], text=True).strip()
    pike_sha = subprocess.check_output(["git", "-C", PIKE_REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
    pi_ver = subprocess.check_output([PI_BIN, "--version"], text=True).strip()
    return {
        "pike_bin": PIKE_BIN,
        "pike_version": pike_ver,
        "pike_git_sha": pike_sha,
        "pi_bin": PI_BIN,
        "pi_version": pi_ver,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    }


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "jsonl")
    parser.add_argument(
        "--sample", action="append", default=[], metavar="ID=PATH",
        help="Read-only JSONL sample; repeat for each input (IDs must be unique)",
    )
    parser.add_argument(
        "--manifest",
        default=os.environ.get("PIKE_BENCH_JSONL_MANIFEST"),
        help="JSON list of {id, src, label?}; alternative to --sample (or env var)",
    )
    return parser.parse_args(argv)


def load_samples(args) -> list[dict[str, str]]:
    samples = []
    if args.manifest:
        raw = json.loads(Path(args.manifest).expanduser().read_text(encoding="utf-8"))
        if not isinstance(raw, list):
            raise ValueError("manifest must contain a JSON list")
        samples.extend({"id": str(x["id"]), "src": str(x["src"]),
                        "label": str(x.get("label", x["id"]))} for x in raw)
    for item in args.sample:
        sample_id, sep, src = item.partition("=")
        if not sep or not sample_id or not src:
            raise ValueError(f"invalid --sample {item!r}; expected ID=PATH")
        samples.append({"id": sample_id, "src": src, "label": sample_id})
    if not samples:
        raise ValueError("provide at least one --sample ID=PATH or --manifest")
    ids = [x["id"] for x in samples]
    if len(ids) != len(set(ids)) or any(not x.replace("_", "").replace("-", "").isalnum() for x in ids):
        raise ValueError("sample IDs must be unique and contain only letters, digits, '_' or '-'")
    for sample in samples:
        path = Path(sample["src"]).expanduser().resolve()
        if not path.is_file():
            raise ValueError(f"sample is not a file: {path}")
        sample["src"] = str(path)
        if sample["label"] == sample["id"]:
            sample["label"] = f"{path.stat().st_size / 1_000_000:.1f} MB"
    return samples


def main(argv=None) -> None:
    global TMP_ROOT, SAMPLES
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    SAMPLES = load_samples(args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-jsonl-")
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    summary: dict[str, Any] = {
        "env": get_env_info(),
        "samples": {},
        "cleanup_verified": False,
    }

    orig_snapshots: dict[str, tuple[int, int, str]] = {}
    for s in SAMPLES:
        p = Path(s["src"])
        st = p.stat()
        orig_snapshots[s["id"]] = (st.st_size, st.st_mtime_ns, sha256_file(p))

    try:
        staged_dir = TMP_ROOT / "staged"
        work_dir = TMP_ROOT / "work"
        empty_cwd = TMP_ROOT / "empty_cwd"
        (TMP_ROOT / "pike-agent").mkdir(parents=True, exist_ok=True)
        (TMP_ROOT / "pi-agent").mkdir(parents=True, exist_ok=True)
        # Session load requires at least one configured provider; the harness
        # never calls the model, so a dummy offline provider is sufficient.
        with open(TMP_ROOT / "pike-agent" / "config.json", "w",
                  encoding="utf-8") as f:
            json.dump({
                "default_model": "localbench/bench-model",
                "providers": {
                    "localbench": {
                        "protocol": "openai_chat_completions",
                        "base_url": "http://127.0.0.1:1/v1",
                        "api_key_env": "BENCH_API_KEY",
                        "models": [{"id": "bench-model", "name": "Bench Model",
                                    "context_window": 128000,
                                    "max_output_tokens": 16384,
                                    "input_modalities": ["text"],
                                    "reasoning_levels": ["low", "high"]}],
                    }
                },
            }, f, indent=2)
        staged_dir.mkdir(parents=True, exist_ok=True)
        work_dir.mkdir(parents=True, exist_ok=True)
        empty_cwd.mkdir(parents=True, exist_ok=True)

        for s in SAMPLES:
            sid = s["id"]
            src_path = Path(s["src"])
            staged_copy = staged_dir / f"{sid}.jsonl"
            staged_copy_pike = staged_dir / f"{sid}.pike_v4.jsonl"
            print(f"\n=== [{sid} / {s['label']}] Staging read-only copy ===", flush=True)
            shutil.copy2(src_path, staged_copy)
            staged_size = staged_copy.stat().st_size
            staged_sha = sha256_file(staged_copy)
            conv_info = convert_pi_v3_jsonl_to_pike_v4(staged_copy, staged_copy_pike)
            staged_pike_size = staged_copy_pike.stat().st_size
            staged_pike_sha = sha256_file(staged_copy_pike)
            if conv_info.get("converted"):
                print(
                    f"  Converted Pi v3 -> Pike v4 staged copy: {staged_pike_size:,} B ({conv_info['lines']:,} lines)",
                    flush=True,
                )

            print(f"[{sid}] Analyzing aggregate metadata...", flush=True)
            meta = analyze_session_metadata(staged_copy)
            print(
                f"  bytes={meta['exact_bytes']:,} ({meta['size_mb_decimal']} MB / {meta['size_mib']} MiB), "
                f"lines={meta['total_lines']:,}, max_line={meta['max_line_bytes']:,} B ({meta['max_line_mb']} MB), "
                f"types={meta['type_counts']}",
                flush=True,
            )
            print(
                f"  active_branch: entries={meta['tree']['active_branch_entries']}, "
                f"msgs={meta['tree']['active_branch_message_total']}, "
                f"compactions={meta['tree']['active_branch_compactions']}, "
                f"pi_ctx_expected={meta['tree']['pi_context_expected_messages']}",
                flush=True,
            )

            sample_entry: dict[str, Any] = {
                "id": sid,
                "label": s["label"],
                "source_basename": src_path.name,
                "metadata": meta,
                "profiles": {},
            }

            for profile in ("pike", "pi_clean"):
                prof_staged = staged_copy_pike if profile == "pike" else staged_copy
                prof_size = staged_pike_size if profile == "pike" else staged_size
                prof_sha = staged_pike_sha if profile == "pike" else staged_sha
                runs: list[dict[str, Any]] = []
                target_repeats = 3
                r = 1
                while r <= target_repeats:
                    res = measure_one_run(
                        profile=profile,
                        staged_copy=prof_staged,
                        staged_sha256=prof_sha,
                        staged_size=prof_size,
                        work_dir=work_dir,
                        empty_cwd=empty_cwd,
                        sample_id=sid,
                        run_idx=r,
                        timeout_s=60.0,
                    )
                    runs.append(res)
                    print(
                        f"  [{sid} {profile} #{r}/{target_repeats}] rc={res['rc']} to={res['timed_out']} "
                        f"ready={res['cold_load_ready_ms']}ms get_msgs={res['get_messages_ms']}ms "
                        f"(parse={res['harness_json_parse_ms']}ms wire={res['messages_wire_mb']}MB) "
                        f"msgs={res['loaded_messages']} (state={res['state_message_count']}) "
                        f"steady_rss={res['loaded_steady_rss_mb']}MB steady_pss={res['loaded_steady_pss_mb']}MB "
                        f"peak_rss={res['peak_rss_mb']}MB peak_pss={res['peak_pss_mb']}MB "
                        f"load_cpu={res['load_cpu_ms']}ms total_cpu={res['total_cpu_ms']}ms "
                        f"mod={res['file_modified']} err_lines={res['stderr']['stderr_line_count']}",
                        flush=True,
                    )
                    if sid == "real_139mb" and r == 1 and res["wall_s"] > 15.0:
                        target_repeats = 2
                    r += 1

                sample_entry["profiles"][profile] = {
                    "repeats": len(runs),
                    "runs": runs,
                    "median": {
                        "cold_load_ready_ms": med([x["cold_load_ready_ms"] for x in runs], 2),
                        "get_messages_ms": med([x["get_messages_ms"] for x in runs], 2),
                        "harness_json_parse_ms": med([x["harness_json_parse_ms"] for x in runs], 2),
                        "loaded_steady_rss_mb": med([x["loaded_steady_rss_mb"] for x in runs], 2),
                        "loaded_steady_pss_mb": med([x["loaded_steady_pss_mb"] for x in runs], 2),
                        "post_get_messages_rss_mb": med([x["post_get_messages_rss_mb"] for x in runs], 2),
                        "post_get_messages_pss_mb": med([x["post_get_messages_pss_mb"] for x in runs], 2),
                        "peak_rss_mb": med([x["peak_rss_mb"] for x in runs], 2),
                        "peak_pss_mb": med([x["peak_pss_mb"] for x in runs], 2),
                        "load_cpu_ms": med([x["load_cpu_ms"] for x in runs], 1),
                        "total_cpu_ms": med([x["total_cpu_ms"] for x in runs], 1),
                        "messages_wire_mb": med([x["messages_wire_mb"] for x in runs], 2),
                        "state_message_count": runs[0]["state_message_count"],
                        "loaded_messages": runs[0]["loaded_messages"],
                        "loaded_role_counts": runs[0]["loaded_role_counts"],
                        "all_ok": all(
                            (x["rc"] == 0 and not x["timed_out"] and x["state_success"] and x["messages_success"])
                            for x in runs
                        ),
                        "any_file_modified": any(x["file_modified"] for x in runs),
                        "stderr_unique_samples": runs[0]["stderr"]["unique_samples"],
                    },
                }

            summary["samples"][sid] = sample_entry
            (OUT_DIR / "summary.json").write_text(
                json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8"
            )
            staged_copy.unlink(missing_ok=True)
            staged_copy_pike.unlink(missing_ok=True)
    finally:
        shutil.rmtree(TMP_ROOT, ignore_errors=True)
        summary["cleanup_verified"] = not TMP_ROOT.exists()

    orig_untouched = True
    for s in SAMPLES:
        p = Path(s["src"])
        st = p.stat()
        if (st.st_size, st.st_mtime_ns, sha256_file(p)) != orig_snapshots[s["id"]]:
            orig_untouched = False
    summary["originals_untouched"] = orig_untouched

    out_path = OUT_DIR / "summary.json"
    out_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\n[DONE] Saved {out_path} | cleanup_verified={summary['cleanup_verified']} "
        f"| originals_untouched={summary['originals_untouched']}",
        flush=True,
    )


if __name__ == "__main__":
    raise SystemExit(main())
