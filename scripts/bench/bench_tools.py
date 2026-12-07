#!/usr/bin/env python3
"""Pike vs Pi Clean Supplemental Benchmark Harness:
  - C1: codemode multi-file structured aggregation (7 arms: Pike default/on-unguided/on-guided/only, Pi default/on/only)
  - C2: codemode multi-tool read-only cross-reference (find + grep + read + bash, 7 arms)
  - C3: codemode multi-tool search -> batch edit -> verify pipeline (7 arms, disposable fixtures)
  - C4: multi-turn codemode Script Store (store/load) cross-turn reuse without output bloat (4 arms: Pike/Pi x on/only)
  - T1: read & bash extreme boundary stress tests (50MB log, 5MB single-line, 20MB bash spill)
  - L1: 10MB & 20MB JSONL cold-load recovery (pure offline, 3 repeats each)
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import json
import os
import re
import select
import shutil
import statistics
import subprocess
import sys
import threading
import time
import uuid
from pathlib import Path
from typing import Any

try:
    from .bench_search import generate_fixture_repo
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
except ImportError:  # Direct execution: python3 scripts/bench/bench_tools.py
    from bench_search import generate_fixture_repo
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
OPENCODE_REPO = str(REPO_ROOT)
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "tools"
FIXTURES_DIR = None
SESSIONS_DIR = None
TMP_ROOT = None

PROVIDER = os.environ.get("PIKE_BENCH_PROVIDER", "magpie")
MODEL = os.environ.get(
    "PIKE_BENCH_MODEL", "opencode-go/deepseek-v4.1-flash"
)
THINKING = os.environ.get("PIKE_BENCH_THINKING", "high")
PROTOCOL_OVERRIDE = os.environ.get("PIKE_BENCH_PROTOCOL") or None

_PIKE_TO_PI_PROTOCOL = {
    "openai_responses": "openai-responses",
    "openai-responses": "openai-responses",
    "openai_chat_completions": "openai-completions",
    "openai-completions": "openai-completions",
    "anthropic_messages": "anthropic-messages",
    "anthropic-messages": "anthropic-messages",
    "gemini": "google-generative-ai",
    "google-generative-ai": "google-generative-ai",
}
_PI_TO_PIKE_PROTOCOL = {
    "openai_responses": "openai_responses",
    "openai-responses": "openai_responses",
    "openai_chat_completions": "openai_chat_completions",
    "openai-completions": "openai_chat_completions",
    "anthropic_messages": "anthropic_messages",
    "anthropic-messages": "anthropic_messages",
    "gemini": "gemini",
    "google-generative-ai": "gemini",
}

CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])

C1_TARGET_DIRS = ["packages/core/src/tool", "packages/core/src/config"]


def apply_pi_agent_settings(agent_dir: Path, settings: dict[str, Any] | None) -> None:
    """Write or clear per-arm settings.json inside an isolated Pi agent directory."""
    agent_dir.mkdir(parents=True, exist_ok=True)
    settings_path = agent_dir / "settings.json"
    if settings is None:
        settings_path.unlink(missing_ok=True)
        return
    settings_path.write_text(json.dumps(settings, indent=2) + "\n", encoding="utf-8")


@dataclass(frozen=True)
class CodemodeArm:
    arm_id: str
    profile: str
    prompt: str
    extra_args: list[str] = field(default_factory=list)
    pi_settings: dict[str, Any] | None = None
    codemode_mode: str = "off"
    guided: bool = False


def build_codemode_arms(
    scenario_prefix: str,
    base_prompt: str,
    guided_suffix: str,
) -> list[CodemodeArm]:
    """Return the 7-arm Pike vs Pi codemode parity matrix for C1-C3."""
    return [
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm1_pike_default",
            profile="pike",
            prompt=base_prompt,
            extra_args=[],
            codemode_mode="off",
            guided=False,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm2_pike_codemode_unguided",
            profile="pike",
            prompt=base_prompt,
            extra_args=["--tools", "+codemode", "--codemode-mode", "on"],
            codemode_mode="on",
            guided=False,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm3_pike_codemode_guided",
            profile="pike",
            prompt=base_prompt + guided_suffix,
            extra_args=["--tools", "+codemode", "--codemode-mode", "on"],
            codemode_mode="on",
            guided=True,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm4_pi_clean_default",
            profile="pi_clean",
            prompt=base_prompt,
            extra_args=[],
            pi_settings=None,
            codemode_mode="off",
            guided=False,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm5_pike_codemode_only",
            profile="pike",
            prompt=base_prompt,
            extra_args=["--codemode-mode", "only"],
            codemode_mode="only",
            guided=False,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm6_pi_codemode_on",
            profile="pi_clean",
            prompt=base_prompt,
            extra_args=["-e", "builtin:codemode", "--tools", "+codemode"],
            pi_settings={"codemode": {"mode": "on"}},
            codemode_mode="on",
            guided=False,
        ),
        CodemodeArm(
            arm_id=f"{scenario_prefix}_arm7_pi_codemode_only",
            profile="pi_clean",
            prompt=base_prompt,
            extra_args=["-e", "builtin:codemode", "--tools", "+codemode"],
            pi_settings={"codemode": {"mode": "only"}},
            codemode_mode="only",
            guided=False,
        ),
    ]


def summarize_codemode_arm_metrics(arm_result: dict[str, Any]) -> dict[str, Any]:
    """Extract normalized parity comparison metrics from a single C1-C3 arm result."""
    ag = arm_result.get("agent") or {}
    tok = ag.get("tokens") or {}
    proc = arm_result.get("proc") or {}
    acc = arm_result.get("accuracy") or {}
    tool_calls = ag.get("tool_calls_by_name") or {}
    tool_errs_by_name = ag.get("tool_errors_by_name") or {}
    codemode_calls = int(tool_calls.get("codemode", 0) or 0)
    return {
        "profile": arm_result.get("profile"),
        "codemode_mode": arm_result.get("codemode_mode"),
        "guided": bool(arm_result.get("guided", False)),
        "rc": arm_result.get("rc"),
        "accuracy_score": acc.get("score"),
        "accuracy_pct": acc.get("score_pct"),
        "wall_s": arm_result.get("wall_s"),
        "turns": ag.get("turns"),
        "total_tool_calls": sum(int(v or 0) for v in tool_calls.values()),
        "codemode_calls": codemode_calls,
        "codemode_triggered": codemode_calls > 0,
        "tool_errors": int(ag.get("tool_errors", 0) or 0),
        "codemode_errors": int(tool_errs_by_name.get("codemode", 0) or 0),
        "input_tokens": int(tok.get("input", 0) or 0),
        "output_tokens": int(tok.get("output", 0) or 0),
        "cache_read_tokens": int(tok.get("cache_read", 0) or 0),
        "total_tokens": int(tok.get("total", 0) or 0),
        "cache_hit_pct": tok.get("cache_hit_pct"),
        "steady_cache_hit_pct": tok.get("steady_cache_hit_pct"),
        "peak_pss_mb": proc.get("self_peak_pss_mb"),
        "peak_rss_mb": proc.get("self_peak_rss_mb"),
    }


def summarize_codemode_trigger_rates(scenarios: dict[str, Any]) -> dict[str, dict[str, Any]]:
    """Aggregate natural trigger rates (mode=on unguided) and routing rates (mode=only) across C1-C3."""
    buckets: dict[str, list[bool]] = {
        "pike_unguided_on": [],
        "pike_only": [],
        "pi_unguided_on": [],
        "pi_only": [],
    }
    for scen in scenarios.values():
        if not isinstance(scen, dict):
            continue
        arms = scen.get("arms") or {}
        for res in arms.values():
            if not isinstance(res, dict):
                continue
            profile = res.get("profile")
            mode = res.get("codemode_mode")
            guided = bool(res.get("guided", False))
            if guided:
                continue
            metrics = summarize_codemode_arm_metrics(res)
            triggered = bool(metrics["codemode_triggered"])
            if profile == "pike" and mode == "on":
                buckets["pike_unguided_on"].append(triggered)
            elif profile == "pike" and mode == "only":
                buckets["pike_only"].append(triggered)
            elif profile == "pi_clean" and mode == "on":
                buckets["pi_unguided_on"].append(triggered)
            elif profile == "pi_clean" and mode == "only":
                buckets["pi_only"].append(triggered)

    out: dict[str, dict[str, Any]] = {}
    for key, flags in buckets.items():
        total = len(flags)
        triggered = sum(1 for f in flags if f)
        out[key] = {
            "triggered": triggered,
            "total": total,
            "rate_pct": round((triggered / total) * 100.0, 1) if total > 0 else 0.0,
        }
    return out


def common_args(
    profile: str,
    mode: str,
    no_session: bool = True,
    session_path: str | None = None,
    session_dir: str | None = None,
    offline: bool = False,
) -> list[str]:
    base_model = ["--provider", PROVIDER, "--model", MODEL, "--thinking", THINKING]
    sess: list[str] = []
    if session_path is not None:
        sess = ["--session", session_path]
    elif session_dir is not None:
        sess = ["--session-dir", session_dir]
    elif no_session:
        sess = ["--no-session"]
    off = ["--offline"] if offline else []
    if profile == "pike":
        return [
            PIKE_BIN,
            "--agent-dir", str(TMP_ROOT / "pike-agent"),
            "--no-daemon",
            "--no-context-files", "--no-approve",
            "--mode",
            mode,
            *sess,
            *off,
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            *base_model,
        ]
    if profile == "pi_clean":
        return [
            PI_BIN,
            "--agent-dir", str(TMP_ROOT / "pi-agent"),
            "--no-context-files",
            "--mode",
            mode,
            *sess,
            *off,
            "--no-extensions",
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            *base_model,
        ]
    raise ValueError(f"Unknown profile: {profile}")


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
                ppid = int(data[rparen + 2 :].split()[1])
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
    def __init__(self, pid: int, interval_s: float = 0.015, record_timeline: bool = False):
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
            self.timeline.append(
                {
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
                }
            )

    def _run(self) -> None:
        while not self.stop_event.is_set():
            self._sample_once()
            self.stop_event.wait(self.interval_s)

    def summary(self, wall_s: float) -> dict[str, Any]:
        utime, stime, cutime, cstime = self.last_stat or (0.0, 0.0, 0.0, 0.0)
        self_cpu = utime + stime
        child_cpu = cutime + cstime
        first_rss = self.rss_samples_kb[0] if self.rss_samples_kb else 0
        min_rss = min(self.rss_samples_kb) if self.rss_samples_kb else 0
        peak_pss = max(self.pss_samples_kb) if self.pss_samples_kb else None
        return {
            "self_start_rss_mb": round(first_rss / 1024, 2),
            "self_min_rss_mb": round(min_rss / 1024, 2),
            "self_peak_rss_mb": round(self.max_hwm_kb / 1024, 2),
            "self_delta_rss_mb": round((self.max_hwm_kb - min_rss) / 1024, 2) if self.rss_samples_kb else 0.0,
            "self_mean_rss_mb": round(statistics.mean(self.rss_samples_kb) / 1024, 2) if self.rss_samples_kb else 0.0,
            "self_end_rss_mb": round(self.rss_samples_kb[-1] / 1024, 2) if self.rss_samples_kb else 0.0,
            "self_peak_pss_mb": round(peak_pss / 1024, 2) if peak_pss is not None else None,
            "self_delta_pss_mb": round((peak_pss - min(self.pss_samples_kb)) / 1024, 2) if peak_pss is not None else None,
            "self_mean_pss_mb": round(statistics.mean(self.pss_samples_kb) / 1024, 2) if self.pss_samples_kb else None,
            "self_end_pss_mb": round(self.pss_samples_kb[-1] / 1024, 2) if self.pss_samples_kb else None,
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


def extract_tool_result_text(evt: dict[str, Any]) -> str:
    res = evt.get("result")
    if isinstance(res, str):
        return res
    if isinstance(res, dict):
        content = res.get("content")
        if isinstance(content, list):
            parts = []
            for item in content:
                if isinstance(item, dict) and item.get("type") == "text":
                    parts.append(item.get("text", ""))
            return "".join(parts)
        if isinstance(content, str):
            return content
    return ""


def parse_jsonl_events(events: list[tuple[float, dict[str, Any]]]) -> dict[str, Any]:
    agent_start_s: float | None = None
    first_token_s: float | None = None
    first_text_s: float | None = None
    first_thinking_s: float | None = None
    turns = 0
    tool_calls: dict[str, int] = {}
    tool_errors = 0
    tool_errors_by_name: dict[str, int] = {}
    nested_tool_calls: dict[str, int] = {}
    nested_tool_errors = 0
    tool_durations_ms: list[float] = []
    tool_records: list[dict[str, Any]] = []
    active_tools: dict[str, dict[str, Any]] = {}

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
            tid = evt.get("toolCallId") or f"{tname}-{len(active_tools)}"
            is_nested = tname != "codemode" and any(v["name"] == "codemode" for v in active_tools.values())
            if is_nested:
                nested_tool_calls[tname] = nested_tool_calls.get(tname, 0) + 1
            else:
                tool_calls[tname] = tool_calls.get(tname, 0) + 1
            active_tools[tid] = {
                "id": tid,
                "name": tname,
                "start_s": rel_s,
                "args": evt.get("args"),
                "nested": is_nested,
            }
        elif etype == "tool_execution_end":
            tid = evt.get("toolCallId") or ""
            tname = evt.get("toolName") or evt.get("name") or "unknown"
            dur_ms = None
            args_obj = None
            is_nested = False
            if tid in active_tools:
                info = active_tools.pop(tid)
                tname = info["name"]
                args_obj = info["args"]
                is_nested = bool(info.get("nested", False))
                dur_ms = round((rel_s - info["start_s"]) * 1000.0, 2)
                if not is_nested:
                    tool_durations_ms.append(dur_ms)
            is_err = bool(evt.get("isError"))
            if is_err:
                if is_nested:
                    nested_tool_errors += 1
                else:
                    tool_errors += 1
                    tool_errors_by_name[tname] = tool_errors_by_name.get(tname, 0) + 1
            res_text = extract_tool_result_text(evt)
            res_details = (evt.get("result") or {}).get("details") if isinstance(evt.get("result"), dict) else None
            record: dict[str, Any] = {
                "toolCallId": tid,
                "name": tname,
                "nested": is_nested,
                "duration_ms": dur_ms,
                "is_error": is_err,
                "result_bytes": len(res_text.encode("utf-8")),
                "result_chars": len(res_text),
                "result_lines": len(res_text.splitlines()),
                "result_preview_head": res_text[:600],
                "result_preview_tail": res_text[-600:] if len(res_text) > 600 else "",
                "details": res_details,
                "args_preview": json.dumps(args_obj, ensure_ascii=False)[:400] if args_obj is not None else None,
            }
            if tname == "codemode":
                code_str = (
                    args_obj.get("code", "")
                    if isinstance(args_obj, dict) and isinstance(args_obj.get("code"), str)
                    else args_obj
                    if isinstance(args_obj, str)
                    else ""
                )
                record["uses_store"] = bool(re.search(r"\bstore\s*\(", code_str))
                record["uses_load"] = bool(re.search(r"\bload\s*\(", code_str))
                record["uses_nested_fs_tools"] = bool(
                    re.search(r"\btools\.(read|find|grep|bash|ls)\b", code_str)
                )
            tool_records.append(record)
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
                per_turn_usage.append(
                    {
                        "input": inp,
                        "output": outp,
                        "cacheRead": cr,
                        "cacheWrite": cw,
                        "reasoning": reas,
                        "totalTokens": tot,
                        "cache_hit_pct": turn_hit,
                        "cost": cost,
                    }
                )
            if msg.get("stopReason"):
                stop_reason = msg.get("stopReason")
            content = msg.get("content")
            if isinstance(content, list):
                txt = "".join(
                    b.get("text", "") for b in content if isinstance(b, dict) and b.get("type") == "text"
                )
                if txt.strip():
                    last_assistant_text = txt
            elif isinstance(content, str) and content.strip():
                last_assistant_text = content

    total_prompt_tokens = total_input + total_cache_read
    cache_hit_pct = round((total_cache_read / total_prompt_tokens) * 100, 1) if total_prompt_tokens > 0 else 0.0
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
        "tool_errors_by_name": tool_errors_by_name,
        "nested_tool_calls_by_name": nested_tool_calls,
        "nested_tool_errors": nested_tool_errors,
        "tool_exec_total_ms": round(sum(tool_durations_ms), 2),
        "tool_records": tool_records,
        "tokens": {
            "input": total_input,
            "output": total_output,
            "cache_read": total_cache_read,
            "cache_write": total_cache_write,
            "reasoning": total_reasoning,
            "total": total_tokens,
            "cache_hit_pct": cache_hit_pct,
            "steady_cache_hit_pct": steady_hit_pct,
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
    env_extra: dict[str, str] | None = None,
    extra_args: list[str] | None = None,
    pi_settings: dict[str, Any] | None = None,
) -> dict[str, Any]:
    if profile == "pi_clean" and TMP_ROOT is not None:
        apply_pi_agent_settings(TMP_ROOT / "pi-agent", pi_settings)
    cmd = [
        *common_args(profile, mode="json", no_session=True),
        *(extra_args or []),
        "-p",
        prompt,
    ]
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    log_path = OUT_DIR / f"{scenario_id}.jsonl"
    err_path = OUT_DIR / f"{scenario_id}.err"
    ans_path = OUT_DIR / f"{scenario_id}.answer.md"

    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdout and proc.stderr
    sampler = ProcSampler(proc.pid, interval_s=0.015, record_timeline=True)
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

    (OUT_DIR / f"{scenario_id}.timeline.json").write_text(json.dumps(sampler.timeline), encoding="utf-8")
    return {
        "scenario": scenario_id,
        "profile": profile,
        "rc": proc.returncode,
        "timed_out": timed_out,
        "wall_s": round(wall_s, 2),
        "proc": proc_stats,
        "agent": {k: v for k, v in parsed.items() if k != "final_text"},
        "answer_chars": len(parsed["final_text"]),
        "answer_preview": parsed["final_text"][:1000],
        "stderr_len": len(stderr_text),
        "log_path": str(log_path),
        "answer_path": str(ans_path),
    }


# ==============================================================================
# Scenario L1: Large History JSONL Cold-Load Recovery (10 MB & 20 MB, offline)
# ==============================================================================
def build_synthetic_session_jsonl(path: Path, target_mb: int) -> dict[str, Any]:
    target_bytes = target_mb * 1024 * 1024
    session_id = str(uuid.uuid4())
    base_ts_ms = 1796300000000

    records: list[dict[str, Any]] = [
        {
            "type": "session",
            "version": 3,
            "id": session_id,
            "timestamp": "2026-12-04T00:00:00.000Z",
            "cwd": OPENCODE_REPO,
        },
        {
            "type": "model_change",
            "id": "e0000001",
            "parentId": None,
            "timestamp": "2026-12-04T00:00:00.100Z",
            "provider": PROVIDER,
            "modelId": MODEL,
        },
        {
            "type": "thinking_level_change",
            "id": "e0000002",
            "parentId": "e0000001",
            "timestamp": "2026-12-04T00:00:00.101Z",
            "thinkingLevel": THINKING,
        },
    ]

    prev_id = "e0000002"
    entry_idx = 3
    message_count = 0
    turn_idx = 0

    def next_id() -> str:
        nonlocal entry_idx
        eid = f"e{entry_idx:07x}"
        entry_idx += 1
        return eid

    def fmt_ts(offset_ms: int) -> str:
        secs = offset_ms // 1000
        ms = offset_ms % 1000
        hh = (secs // 3600) % 24
        mm = (secs // 60) % 60
        ss = secs % 60
        return f"2026-12-04T{hh:02d}:{mm:02d}:{ss:02d}.{ms:03d}Z"

    code_lines = [
        f"  {ln:3d}→ export function processSegment_{ln:02d}(ctx: Context, payload: ReadonlyArray<string>): Result {{"
        f" const acc = payload.map((x, idx) => `${{ctx.id}}:${{idx}}:${{x.trim()}}`); return {{ ok: true, count: acc.length, data: acc }}; }}"
        for ln in range(1, 24)
    ]
    tool_result_code_block = "\n".join(code_lines)

    buf_lines: list[str] = [json.dumps(r, separators=(",", ":")) for r in records]
    current_bytes = sum(len(x) + 1 for x in buf_lines)

    while current_bytes < target_bytes:
        turn_idx += 1
        t_off = turn_idx * 4000

        uid = next_id()
        u_rec = {
            "type": "message",
            "id": uid,
            "parentId": prev_id,
            "timestamp": fmt_ts(t_off),
            "message": {
                "role": "user",
                "content": [
                    {
                        "type": "text",
                        "text": f"Turn {turn_idx}: Inspect packages/core/src/session/segment_{turn_idx}.ts and summarize the handler flow, error propagation, and state transitions.",
                    }
                ],
                "timestamp": base_ts_ms + t_off,
            },
        }
        prev_id = uid
        message_count += 1
        s = json.dumps(u_rec, separators=(",", ":"))
        buf_lines.append(s)
        current_bytes += len(s) + 1

        aid1 = next_id()
        call_id = f"call_{turn_idx:06d}"
        a1_rec = {
            "type": "message",
            "id": aid1,
            "parentId": prev_id,
            "timestamp": fmt_ts(t_off + 900),
            "message": {
                "role": "assistant",
                "content": [
                    {
                        "type": "thinking",
                        "thinking": f"Analyzing turn {turn_idx}. I need to inspect packages/core/src/session/segment_{turn_idx}.ts to verify exported functions, error handling paths, and state mutations before summarizing.",
                    },
                    {
                        "type": "toolCall",
                        "id": call_id,
                        "name": "read",
                        "arguments": {
                            "path": f"packages/core/src/session/segment_{turn_idx}.ts",
                            "offset": 1,
                            "limit": 200,
                        },
                    },
                ],
                "provider": PROVIDER,
                "model": MODEL,
                "usage": {
                    "input": 420 + (turn_idx % 80),
                    "output": 95,
                    "cacheRead": 12000 + turn_idx * 40,
                    "cacheWrite": 0,
                    "totalTokens": 12515 + turn_idx * 40,
                },
                "stopReason": "toolUse",
                "timestamp": base_ts_ms + t_off + 900,
            },
        }
        prev_id = aid1
        message_count += 1
        s = json.dumps(a1_rec, separators=(",", ":"))
        buf_lines.append(s)
        current_bytes += len(s) + 1

        trid = next_id()
        tr_rec = {
            "type": "message",
            "id": trid,
            "parentId": prev_id,
            "timestamp": fmt_ts(t_off + 1100),
            "message": {
                "role": "toolResult",
                "toolCallId": call_id,
                "toolName": "read",
                "content": [
                    {
                        "type": "text",
                        "text": f"File: packages/core/src/session/segment_{turn_idx}.ts (lines 1-23 of 240)\n{tool_result_code_block}",
                    }
                ],
                "isError": False,
                "timestamp": base_ts_ms + t_off + 1100,
            },
        }
        prev_id = trid
        message_count += 1
        s = json.dumps(tr_rec, separators=(",", ":"))
        buf_lines.append(s)
        current_bytes += len(s) + 1

        aid2 = next_id()
        a2_rec = {
            "type": "message",
            "id": aid2,
            "parentId": prev_id,
            "timestamp": fmt_ts(t_off + 2500),
            "message": {
                "role": "assistant",
                "content": [
                    {
                        "type": "text",
                        "text": (
                            f"Summary for segment_{turn_idx}.ts:\n"
                            f"- Defines 23 deterministic pure handler helpers (`processSegment_01`..`processSegment_23`).\n"
                            f"- Each helper trims payload strings, prefixes with `ctx.id` and element index, and returns `{{ ok: true, count, data }}`.\n"
                            f"- No external side effects or mutable shared globals are touched in this segment."
                        ),
                    }
                ],
                "provider": PROVIDER,
                "model": MODEL,
                "usage": {
                    "input": 980,
                    "output": 140,
                    "cacheRead": 12400 + turn_idx * 40,
                    "cacheWrite": 0,
                    "totalTokens": 13520 + turn_idx * 40,
                },
                "stopReason": "stop",
                "timestamp": base_ts_ms + t_off + 2500,
            },
        }
        prev_id = aid2
        message_count += 1
        s = json.dumps(a2_rec, separators=(",", ":"))
        buf_lines.append(s)
        current_bytes += len(s) + 1

    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(buf_lines) + "\n", encoding="utf-8")
    actual_bytes = path.stat().st_size
    return {
        "path": str(path),
        "target_mb": target_mb,
        "actual_bytes": actual_bytes,
        "actual_mb": round(actual_bytes / (1024 * 1024), 2),
        "jsonl_lines": len(buf_lines),
        "expected_messages": message_count,
        "turns": turn_idx,
    }


def measure_one_l1_run(profile: str, src_session: Path, expected_messages: int, run_idx: int) -> dict[str, Any]:
    work_copy = SESSIONS_DIR / f"run_{profile}_{src_session.stem}_{run_idx}.jsonl"
    shutil.copy2(src_session, work_copy)
    try:
        cmd = common_args(profile, mode="rpc", no_session=False, session_path=str(work_copy), offline=True)
        t0 = time.perf_counter()
        proc = subprocess.Popen(
            cmd,
            cwd=OPENCODE_REPO,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        assert proc.stdin and proc.stdout and proc.stderr
        sampler = ProcSampler(proc.pid, interval_s=0.005, record_timeline=False)
        sampler.start()

        proc.stdin.write((json.dumps({"id": "s1", "type": "get_state"}) + "\n").encode("utf-8"))
        proc.stdin.flush()

        buf = b""
        state_ms: float | None = None
        state_msg_count: int | None = None
        messages_ms: float | None = None
        loaded_messages: int | None = None
        messages_payload_bytes = 0

        def read_response_id(target_id: str, timeout_s: float = 60.0) -> tuple[float | None, dict[str, Any] | None, int]:
            nonlocal buf
            deadline = time.perf_counter() + timeout_s
            while time.perf_counter() < deadline:
                r, _, _ = select.select([proc.stdout], [], [], 0.2)
                if r:
                    chunk = os.read(proc.stdout.fileno(), 262144)
                    if not chunk:
                        return None, None, 0
                    buf += chunk
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        try:
                            obj = json.loads(line.decode("utf-8", errors="replace"))
                            if obj.get("type") == "response" and obj.get("id") == target_id:
                                return (time.perf_counter() - t0) * 1000.0, obj, len(line)
                        except json.JSONDecodeError:
                            pass
                elif proc.poll() is not None:
                    return None, None, 0
            return None, None, 0

        state_ms, state_obj, _ = read_response_id("s1", timeout_s=60.0)
        if state_obj and isinstance(state_obj.get("data"), dict):
            state_msg_count = state_obj["data"].get("messageCount")

        time.sleep(0.05)
        st_loaded = read_proc_status(proc.pid)
        pss_loaded = read_proc_pss_kb(proc.pid)
        cpu_after_state = read_proc_stat(proc.pid)

        t_msg0 = time.perf_counter()
        proc.stdin.write((json.dumps({"id": "m1", "type": "get_messages"}) + "\n").encode("utf-8"))
        proc.stdin.flush()
        total_after_msg_ms, msg_obj, messages_payload_bytes = read_response_id("m1", timeout_s=60.0)
        if total_after_msg_ms is not None:
            messages_ms = (time.perf_counter() - t_msg0) * 1000.0
        if msg_obj and isinstance(msg_obj.get("data"), dict):
            msgs = msg_obj["data"].get("messages")
            if isinstance(msgs, list):
                loaded_messages = len(msgs)

        cpu_final = read_proc_stat(proc.pid)
        st_final = read_proc_status(proc.pid)
        pss_final = read_proc_pss_kb(proc.pid)

        try:
            proc.stdin.close()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()
            proc.wait()
        wall_s = time.perf_counter() - t0
        sampler.stop()
        stderr_txt = proc.stderr.read().decode("utf-8", errors="replace")
        proc_stats = sampler.summary(wall_s)

        return {
            "run_idx": run_idx,
            "rc": proc.returncode,
            "cold_load_ready_ms": round(state_ms, 2) if state_ms is not None else None,
            "get_messages_ms": round(messages_ms, 2) if messages_ms is not None else None,
            "state_message_count": state_msg_count,
            "loaded_messages": loaded_messages,
            "expected_messages": expected_messages,
            "verified_full_load": loaded_messages == expected_messages,
            "messages_wire_mb": round(messages_payload_bytes / (1024 * 1024), 2),
            "loaded_steady_rss_mb": round(st_loaded.get("VmRSS", 0) / 1024, 2),
            "loaded_steady_pss_mb": round(pss_loaded / 1024, 2) if pss_loaded is not None else None,
            "post_get_messages_rss_mb": round(st_final.get("VmRSS", 0) / 1024, 2),
            "post_get_messages_pss_mb": round(pss_final / 1024, 2) if pss_final is not None else None,
            "peak_rss_mb": proc_stats["self_peak_rss_mb"],
            "peak_pss_mb": proc_stats["self_peak_pss_mb"],
            "load_cpu_ms": round((cpu_after_state[0] + cpu_after_state[1]) * 1000, 1) if cpu_after_state else None,
            "total_cpu_ms": round((cpu_final[0] + cpu_final[1]) * 1000, 1) if cpu_final else proc_stats["self_cpu_ms"],
            "stderr_len": len(stderr_txt),
        }
    finally:
        work_copy.unlink(missing_ok=True)


def run_l1(repeats: int = 3) -> dict[str, Any]:
    SESSIONS_DIR.mkdir(parents=True, exist_ok=True)
    results: dict[str, Any] = {"sizes": {}}
    try:
        for size_mb in (10, 20):
            src = SESSIONS_DIR / f"synthetic_{size_mb}mb.jsonl"
            meta = build_synthetic_session_jsonl(src, size_mb)
            print(
                f"[L1] Generated {size_mb}MB fixture: {meta['actual_mb']} MB, "
                f"{meta['jsonl_lines']} lines, {meta['expected_messages']} messages",
                flush=True,
            )
            size_entry: dict[str, Any] = {"fixture": meta, "profiles": {}}
            for profile in ("pike", "pi_clean"):
                runs = []
                for r in range(1, repeats + 1):
                    res = measure_one_l1_run(profile, src, meta["expected_messages"], r)
                    runs.append(res)
                    print(
                        f"  [L1 {size_mb}MB {profile} #{r}] ready={res['cold_load_ready_ms']}ms "
                        f"get_msgs={res['get_messages_ms']}ms msgs={res['loaded_messages']}/{meta['expected_messages']} "
                        f"steady_rss={res['loaded_steady_rss_mb']}MB peak_rss={res['peak_rss_mb']}MB "
                        f"peak_pss={res['peak_pss_mb']}MB load_cpu={res['load_cpu_ms']}ms",
                        flush=True,
                    )
                size_entry["profiles"][profile] = {
                    "runs": runs,
                    "median": {
                        "cold_load_ready_ms": round(statistics.median([x["cold_load_ready_ms"] for x in runs if x["cold_load_ready_ms"] is not None]), 2),
                        "get_messages_ms": round(statistics.median([x["get_messages_ms"] for x in runs if x["get_messages_ms"] is not None]), 2),
                        "loaded_steady_rss_mb": round(statistics.median([x["loaded_steady_rss_mb"] for x in runs]), 2),
                        "loaded_steady_pss_mb": round(statistics.median([x["loaded_steady_pss_mb"] for x in runs if x["loaded_steady_pss_mb"] is not None]), 2),
                        "peak_rss_mb": round(statistics.median([x["peak_rss_mb"] for x in runs]), 2),
                        "peak_pss_mb": round(statistics.median([x["peak_pss_mb"] for x in runs if x["peak_pss_mb"] is not None]), 2),
                        "load_cpu_ms": round(statistics.median([x["load_cpu_ms"] for x in runs if x["load_cpu_ms"] is not None]), 1),
                        "total_cpu_ms": round(statistics.median([x["total_cpu_ms"] for x in runs if x["total_cpu_ms"] is not None]), 1),
                        "loaded_messages": runs[0]["loaded_messages"],
                        "all_verified": all(x["verified_full_load"] for x in runs),
                    },
                }
            results["sizes"][f"{size_mb}mb"] = size_entry
    finally:
        shutil.rmtree(SESSIONS_DIR, ignore_errors=True)
    return results


# ==============================================================================
# Scenario T1: read & bash Extreme Boundary Stress Tests
# ==============================================================================
def create_t1_fixtures() -> dict[str, Any]:
    FIXTURES_DIR.mkdir(parents=True, exist_ok=True)
    big_log = FIXTURES_DIR / "big.log"
    pad = "x" * 44
    with open(big_log, "w", encoding="utf-8", buffering=1024 * 1024) as f:
        for i in range(1, 500_001):
            if i == 250_000:
                f.write(f"{i:06d} | 2026-12-04T00:00:00Z | WARN  | worker=01 | marker=NEEDLE_MID_250000 {pad[:21]}\n")
            else:
                f.write(f"{i:06d} | 2026-12-04T00:00:00Z | INFO  | worker=01 | payload={pad}\n")

    min_js = FIXTURES_DIR / "minified.js"
    prefix = "/*minified*/function boot(){var a=1;var b=2;var c=3;var d=4;var e=5;var f=6;var g='start';var m1='"
    m1 = "NEEDLE_HEAD_100"
    mid_pad_len = 2_500_000 - len(prefix) - len(m1) - 10
    m2 = "NEEDLE_MID_2500000"
    chunk = "a=b+1;"
    mid_pad = (chunk * (mid_pad_len // len(chunk) + 1))[:mid_pad_len]
    body_so_far = prefix + m1 + "';/*pad*/" + mid_pad + "var m2='" + m2 + "';"
    tail_len = 5_000_000 - len(body_so_far) - 1
    tail_pad = (chunk * (tail_len // len(chunk) + 1))[:tail_len]
    full_js = body_so_far + tail_pad + "}"
    assert "\n" not in full_js and len(full_js) == 5_000_000
    min_js.write_text(full_js, encoding="utf-8")

    return {
        "big_log": {
            "path": str(big_log),
            "bytes": big_log.stat().st_size,
            "mb": round(big_log.stat().st_size / (1024 * 1024), 2),
            "lines": 500_000,
            "needle": "NEEDLE_MID_250000",
            "needle_line": 250_000,
        },
        "minified_js": {
            "path": str(min_js),
            "bytes": min_js.stat().st_size,
            "mb": round(min_js.stat().st_size / (1024 * 1024), 2),
            "lines": 1,
            "needle_head": "NEEDLE_HEAD_100",
            "needle_head_offset": full_js.index(m1),
            "needle_mid": "NEEDLE_MID_2500000",
            "needle_mid_offset": full_js.index(m2),
        },
    }


def run_t1() -> dict[str, Any]:
    out: dict[str, Any] = {"fixtures": {}, "cases": {}}
    try:
        fixtures = create_t1_fixtures()
        out["fixtures"] = fixtures
        print(
            f"[T1] Created fixtures: big.log={fixtures['big_log']['mb']}MB ({fixtures['big_log']['lines']} lines), "
            f"minified.js={fixtures['minified_js']['mb']}MB (1 line)",
            flush=True,
        )

        big_path = fixtures["big_log"]["path"]
        min_path = fixtures["minified_js"]["path"]

        cases = [
            (
                "T1a_biglog_read",
                (
                    f"Call the `read` tool ONCE on `{big_path}` with `offset: 249995` and `limit: 2000` "
                    f"(do NOT use `bash` or `codemode`). Then reply in <=3 short lines stating: "
                    f"(1) exact marker found on line 250000, (2) whether output was truncated / what continuation offset was indicated."
                ),
            ),
            (
                "T1b_minified_read",
                (
                    f"Call the `read` tool ONCE on `{min_path}` (with no offset/limit, do NOT use `bash` or `codemode`). "
                    f"Then reply in <=3 short lines stating: (1) which `NEEDLE_*` markers appeared in the tool output, "
                    f"(2) what truncation or next-step guidance notice the tool returned."
                ),
            ),
            (
                "T1c_bash_20mb_spill",
                (
                    "Call the `bash` tool ONCE to execute this exact command (do NOT modify it, do NOT use `codemode`):\n"
                    "`python3 -c 'import sys; line=\"A\"*99+\"\\n\"; w=sys.stdout.write; [w(line) for _ in range(209715)]; w(\"SPILL_DONE_OK\\n\")'`\n"
                    "Then reply in <=3 short lines stating: (1) whether `SPILL_DONE_OK` appeared in the returned output, "
                    "(2) the spill/temp full-output file path if reported, (3) exit status."
                ),
            ),
        ]

        for case_id, prompt in cases:
            out["cases"][case_id] = {}
            for profile in ("pike", "pi_clean"):
                marker_val = f"{case_id}_{profile}_{uuid.uuid4().hex[:8]}"
                print(f"[T1] Running {case_id} ({profile})...", flush=True)
                res = run_print_scenario(
                    scenario_id=f"{case_id}_{profile}",
                    profile=profile,
                    prompt=prompt,
                    cwd=str(FIXTURES_DIR),
                    timeout_s=180,
                    env_extra={"PIKE_BENCH_V3_MARKER": marker_val},
                )
                time.sleep(0.3)
                stray = find_procs_with_env_marker("PIKE_BENCH_V3_MARKER", marker_val)
                res["stray_processes"] = stray
                trec = res["agent"]["tool_records"]
                primary = trec[0] if trec else None
                res["primary_tool_summary"] = {
                    "tool_name": primary["name"] if primary else None,
                    "duration_ms": primary["duration_ms"] if primary else None,
                    "is_error": primary["is_error"] if primary else None,
                    "result_bytes": primary["result_bytes"] if primary else 0,
                    "result_chars": primary["result_chars"] if primary else 0,
                    "result_lines": primary["result_lines"] if primary else 0,
                    "details": primary["details"] if primary else None,
                }
                out["cases"][case_id][profile] = res
                print(
                    f"  -> rc={res['rc']} wall={res['wall_s']}s tool={res['primary_tool_summary']['tool_name']} "
                    f"tool_ms={res['primary_tool_summary']['duration_ms']}ms res_bytes={res['primary_tool_summary']['result_bytes']} "
                    f"peak_rss={res['proc']['self_peak_rss_mb']}MB (delta={res['proc']['self_delta_rss_mb']}MB) "
                    f"peak_pss={res['proc']['self_peak_pss_mb']}MB stray={len(stray)}",
                    flush=True,
                )
    finally:
        shutil.rmtree(FIXTURES_DIR, ignore_errors=True)
    return out


# ==============================================================================
# Scenario C1: codemode Multi-File Structured Aggregation (3 Arms, serial)
# ==============================================================================
def compute_c1_ground_truth() -> dict[str, Any]:
    root = Path(OPENCODE_REPO)
    files: list[Path] = []
    for d in C1_TARGET_DIRS:
        files.extend(sorted((root / d).rglob("*.ts")))

    per_file: list[tuple[int, str]] = []
    export_fn_files: list[str] = []
    schema_struct_files: list[str] = []
    effect_import_files: list[str] = []

    for f in files:
        txt = f.read_text(encoding="utf-8")
        lines = len(txt.splitlines())
        rel = str(f.relative_to(root))
        per_file.append((lines, rel))
        if re.search(r"(?m)^export\s+function\b", txt):
            export_fn_files.append(rel)
        if "Schema.Struct(" in txt:
            schema_struct_files.append(rel)
        if re.search(r"""from\s+["']effect["'/]""", txt):
            effect_import_files.append(rel)

    per_file.sort(key=lambda x: (-x[0], x[1]))
    export_fn_files.sort()
    schema_struct_files.sort()

    return {
        "target_dirs": C1_TARGET_DIRS,
        "total_ts_files": len(files),
        "total_lines": sum(x[0] for x in per_file),
        "top5_by_lines": [{"path": p, "lines": n} for n, p in per_file[:5]],
        "export_function_count": len(export_fn_files),
        "export_function_files": export_fn_files,
        "schema_struct_count": len(schema_struct_files),
        "effect_import_count": len(effect_import_files),
    }


def score_c1_answer(answer_text: str, gt: dict[str, Any]) -> dict[str, Any]:
    parsed_json = None
    m = re.search(r"```json\s*(\{.*?\})\s*```", answer_text, flags=re.S)
    if m:
        try:
            parsed_json = json.loads(m.group(1))
        except json.JSONDecodeError:
            parsed_json = None
    if parsed_json is None:
        first = answer_text.find("{")
        last = answer_text.rfind("}")
        if first != -1 and last > first:
            try:
                parsed_json = json.loads(answer_text[first : last + 1])
            except json.JSONDecodeError:
                parsed_json = None

    checks: dict[str, Any] = {
        "parsed_json": parsed_json is not None,
        "total_ts_files_exact": False,
        "total_lines_exact": False,
        "top5_paths_exact": False,
        "top5_lines_exact": False,
        "export_function_count_exact": False,
        "export_function_files_exact": False,
        "schema_struct_count_exact": False,
    }

    if isinstance(parsed_json, dict):
        checks["total_ts_files_exact"] = parsed_json.get("total_ts_files") == gt["total_ts_files"]
        checks["total_lines_exact"] = parsed_json.get("total_lines") == gt["total_lines"]

        top5 = parsed_json.get("top5_by_lines") or []
        if isinstance(top5, list) and len(top5) == 5:
            gt_paths = [x["path"] for x in gt["top5_by_lines"]]
            gt_lines = [x["lines"] for x in gt["top5_by_lines"]]
            got_paths = [str(x.get("path", "")).lstrip("./") for x in top5 if isinstance(x, dict)]
            got_lines = [x.get("lines") for x in top5 if isinstance(x, dict)]
            checks["top5_paths_exact"] = got_paths == gt_paths
            checks["top5_lines_exact"] = got_lines == gt_lines

        checks["export_function_count_exact"] = parsed_json.get("export_function_count") == gt["export_function_count"]
        got_ef = parsed_json.get("export_function_files")
        if isinstance(got_ef, list):
            norm_got = sorted(str(x).lstrip("./") for x in got_ef)
            checks["export_function_files_exact"] = norm_got == sorted(gt["export_function_files"])

        checks["schema_struct_count_exact"] = parsed_json.get("schema_struct_count") == gt["schema_struct_count"]

    score_keys = [
        "total_ts_files_exact",
        "total_lines_exact",
        "top5_paths_exact",
        "top5_lines_exact",
        "export_function_count_exact",
        "export_function_files_exact",
        "schema_struct_count_exact",
    ]
    passed = sum(1 for k in score_keys if checks[k])
    checks["score"] = f"{passed}/{len(score_keys)}"
    checks["score_pct"] = round(passed / len(score_keys) * 100.0, 1)
    checks["extracted"] = parsed_json
    return checks


def run_c1() -> dict[str, Any]:
    gt = compute_c1_ground_truth()
    print(
        f"[C1] Ground truth: {gt['total_ts_files']} files, {gt['total_lines']} lines, "
        f"export_fn={gt['export_function_count']}, Schema.Struct={gt['schema_struct_count']}",
        flush=True,
    )

    base_prompt = (
        "请对当前仓库下的以下两个子目录（递归包含所有 `.ts` 文件，只读扫描，不要修改任何文件）进行精确结构化统计：\n"
        "- `packages/core/src/tool`\n"
        "- `packages/core/src/config`\n\n"
        "请计算出以下 5 项精确指标：\n"
        "1. `total_ts_files`: `.ts` 文件总数\n"
        "2. `total_lines`: 所有这些 `.ts` 文件的总行数（按换行符/行计数，所有文件均以换行结尾）\n"
        "3. `top5_by_lines`: 行数排名前 5 的 `.ts` 文件，按行数降序排列，每项包含仓库相对路径 `path`（如 `packages/core/src/config/normalize.ts`）和精确行数 `lines`\n"
        "4. `export_function_count` 与 `export_function_files`: 包含 `export function` 声明（正则 `/^export\\s+function\\b/m`）的文件总数，以及按字典序排列的完整仓库相对路径列表\n"
        "5. `schema_struct_count`: 文件内容包含字面子串 `Schema.Struct(` 的文件总数\n\n"
        "最终回答请仅输出一个标准 ```json ... ``` 代码块，包含上述键名：`total_ts_files`、`total_lines`、`top5_by_lines`、`export_function_count`、`export_function_files`、`schema_struct_count`。"
    )

    guided_suffix = (
        "\n\n执行方式要求：请优先使用 `codemode` 工具编写一段 JavaScript 脚本，在沙箱内批量调用已挂载的 `tools`（如并发 `tools.read` 遍历目录并读取各文件）一次性完成扫描与聚合计算；"
        "不要逐个在顶层循环调用 `read`，也不要直接用顶层 `bash` 跑 shell/python 脚本来做统计。"
    )

    arms = build_codemode_arms("C1", base_prompt, guided_suffix)

    arm_results: dict[str, Any] = {}
    for arm in arms:
        print(f"[C1] Running {arm.arm_id} ({arm.profile}, mode={arm.codemode_mode})...", flush=True)
        res = run_print_scenario(
            scenario_id=arm.arm_id,
            profile=arm.profile,
            prompt=arm.prompt,
            cwd=OPENCODE_REPO,
            timeout_s=300,
            extra_args=arm.extra_args,
            pi_settings=arm.pi_settings,
        )
        ans_text = Path(res["answer_path"]).read_text(encoding="utf-8")
        res["accuracy"] = score_c1_answer(ans_text, gt)
        res["codemode_mode"] = arm.codemode_mode
        res["guided"] = arm.guided
        res["metrics"] = summarize_codemode_arm_metrics(res)
        arm_results[arm.arm_id] = res
        ag = res["agent"]
        tok = ag["tokens"]
        print(
            f"  -> rc={res['rc']} wall={res['wall_s']}s turns={ag['turns']} "
            f"tools={ag['tool_calls_by_name']} errs={ag['tool_errors']} "
            f"tok_total={tok['total']} in={tok['input']} hit={tok['cache_hit_pct']}% "
            f"rss={res['proc']['self_peak_rss_mb']}MB pss={res['proc']['self_peak_pss_mb']}MB "
            f"acc={res['accuracy']['score']}",
            flush=True,
        )

    return {"ground_truth": gt, "arms": arm_results}


# ==============================================================================
# Helper: Extract JSON block from agent final answer
# ==============================================================================
def _extract_answer_json(answer_text: str) -> dict[str, Any] | None:
    parsed_json = None
    m = re.search(r"```json\s*(\{.*?\})\s*```", answer_text, flags=re.S)
    if m:
        try:
            parsed_json = json.loads(m.group(1))
        except json.JSONDecodeError:
            parsed_json = None
    if parsed_json is None:
        first = answer_text.find("{")
        last = answer_text.rfind("}")
        if first != -1 and last > first:
            try:
                parsed_json = json.loads(answer_text[first : last + 1])
            except json.JSONDecodeError:
                parsed_json = None
    return parsed_json if isinstance(parsed_json, dict) else None


# ==============================================================================
# Scenario C2: codemode Multi-Tool Read-Only Cross-Reference (4 Arms, serial)
#   Combines find + grep + concurrent read across a deterministic multi-package
#   fixture repo (independent of --work-repo layout).
# ==============================================================================
def compute_c2_ground_truth(fixture_root: Path) -> dict[str, Any]:
    hpp_files = sorted(
        p for p in fixture_root.rglob("*.hpp")
        if "build" not in p.parts and "node_modules" not in p.parts
    )
    cpp_files = sorted(
        p for p in fixture_root.rglob("*.cpp")
        if "build" not in p.parts and "node_modules" not in p.parts
    )
    sentinel_pkgs: set[str] = set()
    for f in hpp_files:
        txt = f.read_text(encoding="utf-8")
        if "kHeaderSentinelToken" in txt:
            sentinel_pkgs.add(f.relative_to(fixture_root).parts[1])

    needle_cpp_count = 0
    alpha_pkgs: set[str] = set()
    for f in cpp_files:
        txt = f.read_text(encoding="utf-8")
        if "PIKE_SEARCH_NEEDLE_LITERAL" in txt:
            needle_cpp_count += 1
        if re.search(r"dispatch_handler_[0-9]{2}_alpha\b", txt):
            alpha_pkgs.add(f.relative_to(fixture_root).parts[1])

    pkg00_lines = 0
    for ext in ("*.hpp", "*.cpp"):
        for f in sorted((fixture_root / "packages" / "pkg_00").rglob(ext)):
            pkg00_lines += len(f.read_text(encoding="utf-8").splitlines())

    return {
        "total_hpp_files": len(hpp_files),
        "sentinel_packages": sorted(sentinel_pkgs),
        "needle_cpp_count": needle_cpp_count,
        "alpha_handler_packages": sorted(alpha_pkgs),
        "pkg_00_total_lines": pkg00_lines,
    }


def score_c2_answer(answer_text: str, gt: dict[str, Any]) -> dict[str, Any]:
    parsed = _extract_answer_json(answer_text)
    checks: dict[str, Any] = {
        "parsed_json": parsed is not None,
        "total_hpp_files_exact": False,
        "sentinel_packages_exact": False,
        "needle_cpp_count_exact": False,
        "alpha_handler_packages_exact": False,
        "pkg_00_total_lines_exact": False,
    }
    if parsed is not None:
        checks["total_hpp_files_exact"] = parsed.get("total_hpp_files") == gt["total_hpp_files"]
        sp = parsed.get("sentinel_packages")
        if isinstance(sp, list):
            checks["sentinel_packages_exact"] = sorted(str(x) for x in sp) == gt["sentinel_packages"]
        checks["needle_cpp_count_exact"] = parsed.get("needle_cpp_count") == gt["needle_cpp_count"]
        ap = parsed.get("alpha_handler_packages")
        if isinstance(ap, list):
            checks["alpha_handler_packages_exact"] = sorted(str(x) for x in ap) == gt["alpha_handler_packages"]
        checks["pkg_00_total_lines_exact"] = parsed.get("pkg_00_total_lines") == gt["pkg_00_total_lines"]

    score_keys = [
        "total_hpp_files_exact",
        "sentinel_packages_exact",
        "needle_cpp_count_exact",
        "alpha_handler_packages_exact",
        "pkg_00_total_lines_exact",
    ]
    passed = sum(1 for k in score_keys if checks[k])
    checks["score"] = f"{passed}/{len(score_keys)}"
    checks["score_pct"] = round(passed / len(score_keys) * 100.0, 1)
    checks["extracted"] = parsed
    return checks


def run_c2() -> dict[str, Any]:
    fixture_root = FIXTURES_DIR / "c2_repo"
    if fixture_root.exists():
        shutil.rmtree(fixture_root)
    generate_fixture_repo(fixture_root)
    gt = compute_c2_ground_truth(fixture_root)
    print(
        f"[C2] Ground truth: hpp={gt['total_hpp_files']}, sentinel_pkgs={len(gt['sentinel_packages'])}, "
        f"needle_cpp={gt['needle_cpp_count']}, alpha_pkgs={len(gt['alpha_handler_packages'])}, "
        f"pkg_00_lines={gt['pkg_00_total_lines']}",
        flush=True,
    )

    base_prompt = (
        "请对当前仓库（遵循 `.gitignore`，排除 `build/` 和 `node_modules/`，只读不要修改任何文件）进行跨文件多维度交叉分析，"
        "精确计算以下 5 项指标：\n"
        "1. `total_hpp_files`: 仓库中所有被跟踪 `.hpp` 文件总数\n"
        "2. `sentinel_packages`: 头文件（`.hpp`）中包含 `kHeaderSentinelToken` 的包名列表（如 `pkg_00`，去重并按字典序排序）\n"
        "3. `needle_cpp_count`: 包含字面量 `PIKE_SEARCH_NEEDLE_LITERAL` 的 `.cpp` 文件总数\n"
        "4. `alpha_handler_packages`: `.cpp` 文件中包含 `dispatch_handler_XX_alpha`（两位数字）的包名列表（去重并按字典序排序）\n"
        "5. `pkg_00_total_lines`: `packages/pkg_00` 下所有 `.hpp` 与 `.cpp` 文件的总行数之和\n\n"
        "最终回答请仅输出一个标准 ```json ... ``` 代码块，包含键名："
        "`total_hpp_files`、`sentinel_packages`、`needle_cpp_count`、`alpha_handler_packages`、`pkg_00_total_lines`。"
    )
    guided_suffix = (
        "\n\n执行方式要求：请优先使用 `codemode` 工具编写一段 JavaScript 脚本，"
        "在沙箱内组合调用 `tools.find`、`tools.grep` 与并发 `tools.read({ path, structured: true })` 一次性完成多维度查询与聚合，"
        "不要拆成多轮顶层工具调用。"
    )

    arms = build_codemode_arms("C2", base_prompt, guided_suffix)

    arm_results: dict[str, Any] = {}
    for arm in arms:
        print(f"[C2] Running {arm.arm_id} ({arm.profile}, mode={arm.codemode_mode})...", flush=True)
        res = run_print_scenario(
            scenario_id=arm.arm_id,
            profile=arm.profile,
            prompt=arm.prompt,
            cwd=str(fixture_root),
            timeout_s=300,
            extra_args=arm.extra_args,
            pi_settings=arm.pi_settings,
        )
        ans_text = Path(res["answer_path"]).read_text(encoding="utf-8")
        res["accuracy"] = score_c2_answer(ans_text, gt)
        res["codemode_mode"] = arm.codemode_mode
        res["guided"] = arm.guided
        res["metrics"] = summarize_codemode_arm_metrics(res)
        arm_results[arm.arm_id] = res
        ag = res["agent"]
        tok = ag["tokens"]
        print(
            f"  -> rc={res['rc']} wall={res['wall_s']}s turns={ag['turns']} "
            f"tools={ag['tool_calls_by_name']} errs={ag['tool_errors']} "
            f"tok_total={tok['total']} in={tok['input']} hit={tok['cache_hit_pct']}% "
            f"rss={res['proc']['self_peak_rss_mb']}MB pss={res['proc']['self_peak_pss_mb']}MB "
            f"acc={res['accuracy']['score']}",
            flush=True,
        )

    return {"ground_truth": gt, "arms": arm_results}


# ==============================================================================
# Scenario C3: codemode Multi-Tool Search -> Batch Edit -> Verify (4 Arms)
#   Each arm runs in its own fresh disposable fixture copy.
# ==============================================================================
C3_TARGET_PACKAGES = [f"pkg_{i:02d}" for i in range(4)]


def score_c3_answer(answer_text: str, repo_root: Path) -> dict[str, Any]:
    parsed = _extract_answer_json(answer_text)
    expected_files = [f"packages/{pkg}/README.md" for pkg in C3_TARGET_PACKAGES]

    disk_targets_ok = True
    for pkg in C3_TARGET_PACKAGES:
        readme = repo_root / "packages" / pkg / "README.md"
        txt = readme.read_text(encoding="utf-8") if readme.is_file() else ""
        if f"VERIFIED_TAG: {pkg}" not in txt:
            disk_targets_ok = False
            break

    disk_others_untouched = True
    for p in range(4, 24):
        readme = repo_root / "packages" / f"pkg_{p:02d}" / "README.md"
        txt = readme.read_text(encoding="utf-8") if readme.is_file() else ""
        if "VERIFIED_TAG:" in txt:
            disk_others_untouched = False
            break

    checks: dict[str, Any] = {
        "parsed_json": parsed is not None,
        "edited_files_exact": False,
        "verified_count_exact": False,
        "disk_targets_ok": disk_targets_ok,
        "disk_others_untouched": disk_others_untouched,
    }
    if parsed is not None:
        ef = parsed.get("edited_files")
        if isinstance(ef, list):
            norm = sorted(str(x).lstrip("./") for x in ef)
            checks["edited_files_exact"] = norm == expected_files
        checks["verified_count_exact"] = parsed.get("verified_count") == len(C3_TARGET_PACKAGES)

    score_keys = [
        "edited_files_exact",
        "verified_count_exact",
        "disk_targets_ok",
        "disk_others_untouched",
    ]
    passed = sum(1 for k in score_keys if checks[k])
    checks["score"] = f"{passed}/{len(score_keys)}"
    checks["score_pct"] = round(passed / len(score_keys) * 100.0, 1)
    checks["extracted"] = parsed
    return checks


def run_c3() -> dict[str, Any]:
    base_prompt = (
        "请在当前仓库完成一次跨文件搜索、批量修改并验证的任务：\n"
        "1. 定位 `packages/pkg_00` 到 `packages/pkg_03` 这 4 个包下的 `README.md` 文件（其他包的 `README.md` 不要修改）。\n"
        "2. 在这 4 个 `README.md` 文件末尾各追加一行 `VERIFIED_TAG: <pkg_name>`（例如 `packages/pkg_00/README.md` 追加 `VERIFIED_TAG: pkg_00`）。\n"
        "3. 修改完成后通过搜索或 shell 命令验证：恰好这 4 个文件包含各自对应的 `VERIFIED_TAG: <pkg_name>`，且其他包的 `README.md` 未被修改。\n\n"
        "最终回答请仅输出一个标准 ```json ... ``` 代码块，包含键名：\n"
        "- `edited_files`: 按字典序排列的已修改仓库相对路径列表\n"
        "- `verified_count`: 验证通过的文件数量（整数）"
    )
    guided_suffix = (
        "\n\n执行方式要求：请优先使用 `codemode` 工具编写一段 JavaScript 脚本，"
        "在沙箱内串联调用 `tools.grep`/`tools.find`、`tools.read`、`tools.edit` 与 `tools.bash` 一次性完成定位、批量编辑与校验。"
    )

    arms = build_codemode_arms("C3", base_prompt, guided_suffix)

    arm_results: dict[str, Any] = {}
    for arm in arms:
        arm_repo = FIXTURES_DIR / f"c3_{arm.arm_id}"
        if arm_repo.exists():
            shutil.rmtree(arm_repo)
        generate_fixture_repo(arm_repo)
        print(f"[C3] Running {arm.arm_id} ({arm.profile}, mode={arm.codemode_mode})...", flush=True)
        res = run_print_scenario(
            scenario_id=arm.arm_id,
            profile=arm.profile,
            prompt=arm.prompt,
            cwd=str(arm_repo),
            timeout_s=300,
            extra_args=arm.extra_args,
            pi_settings=arm.pi_settings,
        )
        ans_text = Path(res["answer_path"]).read_text(encoding="utf-8")
        res["accuracy"] = score_c3_answer(ans_text, arm_repo)
        res["codemode_mode"] = arm.codemode_mode
        res["guided"] = arm.guided
        res["metrics"] = summarize_codemode_arm_metrics(res)
        arm_results[arm.arm_id] = res
        ag = res["agent"]
        tok = ag["tokens"]
        print(
            f"  -> rc={res['rc']} wall={res['wall_s']}s turns={ag['turns']} "
            f"tools={ag['tool_calls_by_name']} errs={ag['tool_errors']} "
            f"tok_total={tok['total']} in={tok['input']} hit={tok['cache_hit_pct']}% "
            f"rss={res['proc']['self_peak_rss_mb']}MB pss={res['proc']['self_peak_pss_mb']}MB "
            f"acc={res['accuracy']['score']}",
            flush=True,
        )

    return {"target_packages": C3_TARGET_PACKAGES, "arms": arm_results}


# ==============================================================================
# Scenario C4: Multi-Turn Script Store (store/load) Cross-Turn Reuse (4 Arms)
# ==============================================================================
C4_STORE_KEY = "pkg_index"
C4_MAX_TURN1_ANSWER_CHARS = 300


def compute_c4_ground_truth(fixture_root: Path) -> dict[str, Any]:
    pkg_dirs = sorted(
        p for p in (fixture_root / "packages").iterdir() if p.is_dir()
    )
    per_pkg_lines: list[tuple[int, str]] = []
    both_sentinel_and_alpha: list[str] = []
    sentinel_only_count = 0
    total_lines_all = 0

    for pkg_dir in pkg_dirs:
        pkg = pkg_dir.name
        hpp_files = sorted(pkg_dir.rglob("*.hpp"))
        cpp_files = sorted(pkg_dir.rglob("*.cpp"))
        has_sentinel = False
        has_alpha = False
        lines = 0
        for f in hpp_files:
            txt = f.read_text(encoding="utf-8")
            lines += len(txt.splitlines())
            if "kHeaderSentinelToken" in txt:
                has_sentinel = True
        for f in cpp_files:
            txt = f.read_text(encoding="utf-8")
            lines += len(txt.splitlines())
            if re.search(r"dispatch_handler_[0-9]{2}_alpha\b", txt):
                has_alpha = True
        total_lines_all += lines
        per_pkg_lines.append((lines, pkg))
        if has_sentinel and has_alpha:
            both_sentinel_and_alpha.append(pkg)
        elif has_sentinel:
            sentinel_only_count += 1

    per_pkg_lines.sort(key=lambda item: (-item[0], item[1]))
    both_sentinel_and_alpha.sort()
    return {
        "total_packages": len(pkg_dirs),
        "both_sentinel_and_alpha_packages": both_sentinel_and_alpha,
        "top3_packages_by_lines": [
            {"package": pkg, "lines": lines} for lines, pkg in per_pkg_lines[:3]
        ],
        "total_lines_all_packages": total_lines_all,
        "sentinel_only_count": sentinel_only_count,
    }


def build_c4_arms() -> list[CodemodeArm]:
    """Return the 4-arm Pike vs Pi Script Store (store/load) verification matrix."""
    return [
        CodemodeArm(
            arm_id="C4_arm1_pike_codemode_on",
            profile="pike",
            prompt="",
            extra_args=["--tools", "+codemode", "--codemode-mode", "on"],
            codemode_mode="on",
            guided=True,
        ),
        CodemodeArm(
            arm_id="C4_arm2_pike_codemode_only",
            profile="pike",
            prompt="",
            extra_args=["--codemode-mode", "only"],
            codemode_mode="only",
            guided=True,
        ),
        CodemodeArm(
            arm_id="C4_arm3_pi_codemode_on",
            profile="pi_clean",
            prompt="",
            extra_args=["-e", "builtin:codemode", "--tools", "+codemode"],
            pi_settings={"codemode": {"mode": "on"}},
            codemode_mode="on",
            guided=True,
        ),
        CodemodeArm(
            arm_id="C4_arm4_pi_codemode_only",
            profile="pi_clean",
            prompt="",
            extra_args=["-e", "builtin:codemode", "--tools", "+codemode"],
            pi_settings={"codemode": {"mode": "only"}},
            codemode_mode="only",
            guided=True,
        ),
    ]


def find_session_jsonl(session_dir: Path) -> Path | None:
    """Return the newest persisted session .jsonl file created under session_dir."""
    if not session_dir.is_dir():
        return None
    candidates = sorted(
        (p for p in session_dir.rglob("*.jsonl") if p.is_file()),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return candidates[0] if candidates else None


def session_has_codemode_store_key(session_path: Path | None, key: str) -> bool:
    """Verify the persisted session JSONL recorded a non-null Script Store entry for key."""
    if session_path is None or not session_path.is_file():
        return False
    try:
        for line in session_path.read_text(encoding="utf-8", errors="replace").splitlines():
            if not line.strip():
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if not isinstance(obj, dict):
                continue
            # Pike format: {"type": "codemode_store", "writes": {"pkg_index": "<json>"}}
            if obj.get("type") == "codemode_store":
                writes = obj.get("writes")
                if isinstance(writes, dict) and writes.get(key) is not None:
                    return True
            # Pi format: {"type": "custom", "customType": "codemode-store", "data": {"set": {"pkg_index": ...}}}
            if obj.get("type") == "custom" and obj.get("customType") == "codemode-store":
                data = obj.get("data")
                if isinstance(data, dict):
                    set_map = data.get("set")
                    if isinstance(set_map, dict) and key in set_map and set_map[key] is not None:
                        return True
    except OSError:
        return False
    return False


def score_c4_run(
    turn1_agent: dict[str, Any],
    turn1_text: str,
    turn2_agent: dict[str, Any],
    turn2_text: str,
    gt: dict[str, Any],
    session_path: Path | None,
) -> dict[str, Any]:
    t1_records = turn1_agent.get("tool_records") or []
    t2_records = turn2_agent.get("tool_records") or []
    t2_calls = turn2_agent.get("tool_calls_by_name") or {}
    t2_nested_calls = turn2_agent.get("nested_tool_calls_by_name") or {}

    turn1_used_codemode_store = any(
        r.get("name") == "codemode" and not r.get("is_error") and bool(r.get("uses_store"))
        for r in t1_records
    )
    t1_stripped = turn1_text.strip()
    turn1_compact_output = 0 < len(t1_stripped) <= C4_MAX_TURN1_ANSWER_CHARS
    session_persisted_store = session_has_codemode_store_key(session_path, C4_STORE_KEY)

    t2_direct_fs_tools = any(
        int(t2_calls.get(name, 0) or 0) > 0 for name in ("read", "find", "grep", "bash", "ls")
    )
    t2_nested_fs_tools = any(
        int(t2_nested_calls.get(name, 0) or 0) > 0 for name in ("read", "find", "grep", "bash", "ls")
    )
    t2_codemode_records = [r for r in t2_records if r.get("name") == "codemode"]
    turn2_loaded_without_rescan = (
        len(t2_codemode_records) >= 1
        and any(not r.get("is_error") and bool(r.get("uses_load")) for r in t2_codemode_records)
        and not t2_direct_fs_tools
        and not t2_nested_fs_tools
        and not any(bool(r.get("uses_nested_fs_tools")) for r in t2_codemode_records)
    )

    parsed = _extract_answer_json(turn2_text)
    checks: dict[str, Any] = {
        "parsed_json": parsed is not None,
        "turn1_used_codemode_store": turn1_used_codemode_store,
        "turn1_compact_output": turn1_compact_output,
        "session_persisted_store": session_persisted_store,
        "turn2_loaded_without_rescan": turn2_loaded_without_rescan,
        "loaded_from_store_exact": False,
        "total_packages_exact": False,
        "both_sentinel_and_alpha_exact": False,
        "top3_packages_exact": False,
        "total_lines_all_packages_exact": False,
        "sentinel_only_count_exact": False,
    }

    if parsed is not None:
        checks["loaded_from_store_exact"] = parsed.get("loaded_from_store") is True
        checks["total_packages_exact"] = parsed.get("total_packages") == gt["total_packages"]
        both = parsed.get("both_sentinel_and_alpha_packages")
        if isinstance(both, list):
            checks["both_sentinel_and_alpha_exact"] = sorted(str(x) for x in both) == gt["both_sentinel_and_alpha_packages"]
        top3 = parsed.get("top3_packages_by_lines")
        if isinstance(top3, list) and len(top3) == 3:
            norm_top3 = [
                {"package": str(x.get("package", "")), "lines": x.get("lines")}
                for x in top3
                if isinstance(x, dict)
            ]
            checks["top3_packages_exact"] = norm_top3 == gt["top3_packages_by_lines"]
        checks["total_lines_all_packages_exact"] = (
            parsed.get("total_lines_all_packages") == gt["total_lines_all_packages"]
        )
        checks["sentinel_only_count_exact"] = (
            parsed.get("sentinel_only_count") == gt["sentinel_only_count"]
        )

    score_keys = [
        "turn1_used_codemode_store",
        "turn1_compact_output",
        "session_persisted_store",
        "turn2_loaded_without_rescan",
        "loaded_from_store_exact",
        "total_packages_exact",
        "both_sentinel_and_alpha_exact",
        "top3_packages_exact",
        "total_lines_all_packages_exact",
        "sentinel_only_count_exact",
    ]
    passed = sum(1 for k in score_keys if checks[k])
    checks["score"] = f"{passed}/{len(score_keys)}"
    checks["score_pct"] = round(passed / len(score_keys) * 100.0, 1)
    checks["turn1_answer_chars"] = len(t1_stripped)
    checks["extracted"] = parsed
    return checks


def run_rpc_multi_turn_scenario(
    scenario_id: str,
    profile: str,
    prompts: list[str],
    cwd: str,
    session_dir: Path,
    timeout_per_turn_s: int = 240,
    extra_args: list[str] | None = None,
    pi_settings: dict[str, Any] | None = None,
) -> dict[str, Any]:
    if profile == "pi_clean" and TMP_ROOT is not None:
        apply_pi_agent_settings(TMP_ROOT / "pi-agent", pi_settings)
    if session_dir.exists():
        shutil.rmtree(session_dir)
    session_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        *common_args(profile, mode="rpc", no_session=False, session_dir=str(session_dir)),
        *(extra_args or []),
    ]
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    log_path = OUT_DIR / f"{scenario_id}.jsonl"
    err_path = OUT_DIR / f"{scenario_id}.err"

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
    sampler = ProcSampler(proc.pid, interval_s=0.015, record_timeline=True)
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

    turn_results: list[dict[str, Any]] = []
    all_events: list[tuple[float, dict[str, Any]]] = []
    timed_out = False

    if ok_init:
        for idx, prompt in enumerate(prompts, start=1):
            sampler.phase = f"turn_{idx}"
            turn_t0 = time.perf_counter()
            req = {"id": f"prompt-{idx}", "type": "prompt", "message": prompt}
            try:
                proc.stdin.write((json.dumps(req) + "\n").encode("utf-8"))
                proc.stdin.flush()
            except OSError:
                timed_out = True
                break

            ok_turn, evts = read_until(lambda e: e.get("type") == "agent_settled", timeout_per_turn_s)
            turn_wall_s = time.perf_counter() - turn_t0
            all_events.extend(evts)
            if not ok_turn:
                timed_out = True

            rel_offset = turn_t0 - t0
            rel_evts = [(max(0.0, ts - rel_offset), e) for ts, e in evts]
            parsed = parse_jsonl_events(rel_evts)
            ans_path = OUT_DIR / f"{scenario_id}_turn{idx}.answer.md"
            ans_path.write_text(parsed["final_text"], encoding="utf-8")
            turn_results.append(
                {
                    "user_turn": idx,
                    "completed": ok_turn,
                    "wall_s": round(turn_wall_s, 2),
                    "answer_chars": len(parsed["final_text"]),
                    "answer_path": str(ans_path),
                    "agent": {k: v for k, v in parsed.items() if k != "final_text"},
                }
            )
            if not ok_turn:
                break

    try:
        proc.stdin.close()
        proc.wait(timeout=10)
    except Exception:
        proc.kill()
        proc.wait()

    wall_s = time.perf_counter() - t0
    sampler.stop()
    err_thread.join(timeout=2.0)

    log_path.write_bytes(b"\n".join(raw_lines) + b"\n")
    stderr_text = b"".join(stderr_chunks).decode("utf-8", errors="replace")
    err_path.write_text(stderr_text, encoding="utf-8")
    (OUT_DIR / f"{scenario_id}.timeline.json").write_text(json.dumps(sampler.timeline), encoding="utf-8")

    session_file = find_session_jsonl(session_dir)
    combined = parse_jsonl_events(all_events)
    return {
        "scenario": scenario_id,
        "profile": profile,
        "rc": proc.returncode,
        "ready_ok": ok_init,
        "ready_ms": ready_ms,
        "timed_out": timed_out,
        "wall_s": round(wall_s, 2),
        "proc": sampler.summary(wall_s),
        "agent": {k: v for k, v in combined.items() if k != "final_text"},
        "turns": turn_results,
        "session_dir": str(session_dir),
        "session_path": str(session_file) if session_file else None,
        "stderr_len": len(stderr_text),
        "log_path": str(log_path),
    }


def run_c4() -> dict[str, Any]:
    fixture_root = FIXTURES_DIR / "c4_repo"
    if fixture_root.exists():
        shutil.rmtree(fixture_root)
    generate_fixture_repo(fixture_root)
    gt = compute_c4_ground_truth(fixture_root)
    print(
        f"[C4] Ground truth: pkgs={gt['total_packages']}, both={len(gt['both_sentinel_and_alpha_packages'])}, "
        f"sentinel_only={gt['sentinel_only_count']}, total_lines={gt['total_lines_all_packages']}",
        flush=True,
    )

    turn1_prompt = (
        "第 1 轮任务（索引并持久化到 Script Store）：\n"
        "请使用 `codemode` 工具编写一段 JavaScript 脚本，只读扫描当前仓库 `packages/` 下的全部 24 个包（排除 `build/` 和 `node_modules/`），"
        "为每个包计算以下结构化对象：\n"
        "- `package`: 包名（如 `pkg_00`）\n"
        "- `total_lines`: 该包下所有 `.hpp` 与 `.cpp` 文件的总行数之和（按换行/行计数）\n"
        "- `has_sentinel`: 该包 `.hpp` 文件中是否包含 `kHeaderSentinelToken`（布尔值）\n"
        "- `has_alpha`: 该包 `.cpp` 文件中是否包含匹配 `/dispatch_handler_[0-9]{2}_alpha\\b/` 的文本（布尔值）\n\n"
        f"在同一个 `codemode` 脚本中，调用 `store(\"{C4_STORE_KEY}\", records)` 将完整的 24 条记录数组持久化到 Script Store，"
        "脚本仅返回简短确认（例如 `{ stored_count: records.length }`）。\n"
        "最终回复必须极其精简（少于 200 字符，只回复一行如 `STORED: 24 packages`），绝对不要在助手回复中输出逐包明细或完整数据表。"
    )
    turn2_prompt = (
        "第 2 轮任务（仅从 Script Store 读取并计算派生指标）：\n"
        f"请调用 `codemode`，使用 `load(\"{C4_STORE_KEY}\")` 取出第 1 轮持久化的 24 包索引数据。\n"
        "重要约束：本轮**禁止**重新扫描或读取仓库文件（不要调用 `tools.read`、`tools.find`、`tools.grep`、`tools.bash`、`tools.ls` 或任何顶层文件/shell 工具），"
        "完全基于 `load(\"pkg_index\")` 的返回值计算以下 6 项指标：\n"
        "1. `loaded_from_store`: 布尔值（确认 `Array.isArray(data) && data.length === 24`）\n"
        "2. `total_packages`: 总包数（整数）\n"
        "3. `both_sentinel_and_alpha_packages`: 同时满足 `has_sentinel && has_alpha` 的包名列表（按字典序升序排序）\n"
        "4. `top3_packages_by_lines`: 按 `total_lines` 降序（行数相同按 `package` 字典序升序）排名前 3 的包，每项为 `{\"package\": \"pkg_XX\", \"lines\": N}`\n"
        "5. `total_lines_all_packages`: 全部 24 个包的 `total_lines` 之和\n"
        "6. `sentinel_only_count`: 满足 `has_sentinel && !has_alpha` 的包数量（整数）\n\n"
        "最终回答请仅输出一个标准 ```json ... ``` 代码块，包含上述 6 个键名。"
    )

    arms = build_c4_arms()
    arm_results: dict[str, Any] = {}
    for arm in arms:
        session_dir = SESSIONS_DIR / arm.arm_id
        print(f"[C4] Running {arm.arm_id} ({arm.profile}, mode={arm.codemode_mode})...", flush=True)
        res = run_rpc_multi_turn_scenario(
            scenario_id=arm.arm_id,
            profile=arm.profile,
            prompts=[turn1_prompt, turn2_prompt],
            cwd=str(fixture_root),
            session_dir=session_dir,
            timeout_per_turn_s=240,
            extra_args=arm.extra_args,
            pi_settings=arm.pi_settings,
        )
        t1 = res["turns"][0] if len(res["turns"]) >= 1 else {"agent": {}, "answer_path": ""}
        t2 = res["turns"][1] if len(res["turns"]) >= 2 else {"agent": {}, "answer_path": ""}
        t1_text = Path(t1["answer_path"]).read_text(encoding="utf-8") if t1.get("answer_path") else ""
        t2_text = Path(t2["answer_path"]).read_text(encoding="utf-8") if t2.get("answer_path") else ""
        persisted_path = Path(res["session_path"]) if res.get("session_path") else None
        res["accuracy"] = score_c4_run(t1["agent"], t1_text, t2["agent"], t2_text, gt, persisted_path)
        res["codemode_mode"] = arm.codemode_mode
        res["guided"] = arm.guided
        res["metrics"] = summarize_codemode_arm_metrics(res)
        arm_results[arm.arm_id] = res
        ag = res["agent"]
        tok = ag["tokens"]
        print(
            f"  -> rc={res['rc']} wall={res['wall_s']}s turns={ag['turns']} "
            f"tools={ag['tool_calls_by_name']} errs={ag['tool_errors']} "
            f"t1_chars={res['accuracy']['turn1_answer_chars']} "
            f"persisted={res['accuracy']['session_persisted_store']} "
            f"no_rescan={res['accuracy']['turn2_loaded_without_rescan']} "
            f"tok_total={tok['total']} hit={tok['cache_hit_pct']}% "
            f"pss={res['proc']['self_peak_pss_mb']}MB acc={res['accuracy']['score']}",
            flush=True,
        )

    return {"ground_truth": gt, "arms": arm_results}


def get_env_info() -> dict[str, Any]:
    pike_ver = subprocess.check_output([PIKE_BIN, "--version"], text=True).strip()
    pike_sha = subprocess.check_output(["git", "-C", PIKE_REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
    pi_ver = subprocess.check_output([PI_BIN, "--version"], text=True).strip()
    opencode_sha = subprocess.check_output(["git", "-C", OPENCODE_REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
    protocols = (
        resolve_effective_protocols(TMP_ROOT, PROVIDER, MODEL)
        if TMP_ROOT is not None
        else {"pike_protocol": None, "pi_protocol": None}
    )
    return {
        "pike_bin": PIKE_BIN,
        "pike_version": pike_ver,
        "pike_git_sha": pike_sha,
        "pi_bin": PI_BIN,
        "pi_version": pi_ver,
        "opencode_repo": OPENCODE_REPO,
        "opencode_git_sha": opencode_sha,
        "provider": PROVIDER,
        "model": MODEL,
        "thinking": THINKING,
        "protocol_override": PROTOCOL_OVERRIDE,
        **protocols,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    }


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "tools", work_repo=True)
    parser.add_argument(
        "--only",
        choices=["all", "l1", "t1", "c1", "c2", "c3", "c4", "codemode"],
        default="all",
        help="t1/c1/c2/c3/c4/codemode require a configured online provider",
    )
    parser.add_argument(
        "--protocol",
        default=PROTOCOL_OVERRIDE,
        help="Override wire protocol in isolated benchmark configs (e.g. openai_responses; or PIKE_BENCH_PROTOCOL)",
    )
    return parser.parse_args(argv)


def resolve_effective_protocols(tmp_root: Path, provider: str, model: str) -> dict[str, str | None]:
    """Read effective wire protocols from the isolated Pike config.json and Pi models.json."""
    pike_protocol: str | None = None
    pike_cfg_path = tmp_root / "pike-agent" / "config.json"
    if pike_cfg_path.is_file():
        try:
            cfg = json.loads(pike_cfg_path.read_text(encoding="utf-8"))
            prov = (cfg.get("providers") or {}).get(provider)
            if isinstance(prov, dict) and isinstance(prov.get("protocol"), str):
                pike_protocol = prov["protocol"]
        except (OSError, json.JSONDecodeError):
            pass

    pi_protocol: str | None = None
    pi_models_path = tmp_root / "pi-agent" / "models.json"
    if pi_models_path.is_file():
        try:
            models_cfg = json.loads(pi_models_path.read_text(encoding="utf-8"))
            prov = (models_cfg.get("providers") or {}).get(provider)
            if isinstance(prov, dict):
                if isinstance(prov.get("api"), str):
                    pi_protocol = prov["api"]
                for m in prov.get("models") or []:
                    if isinstance(m, dict) and m.get("id") == model and isinstance(m.get("api"), str):
                        pi_protocol = m["api"]
                        break
        except (OSError, json.JSONDecodeError):
            pass

    return {"pike_protocol": pike_protocol, "pi_protocol": pi_protocol}


def seed_isolated_provider_configs(
    orig_home: Path,
    tmp_root: Path,
    *,
    provider: str | None = None,
    model: str | None = None,
    protocol_override: str | None = None,
) -> None:
    """Copy read-only provider/model configs into the isolated tmp_root without touching user home."""
    pike_agent = tmp_root / "pike-agent"
    pi_agent = tmp_root / "pi-agent"
    xdg_pike = tmp_root / "home" / ".config" / "pike"
    for d in (pike_agent, pi_agent, xdg_pike):
        d.mkdir(parents=True, exist_ok=True)

    for src, dst in (
        (orig_home / ".config" / "pike" / "config.json", pike_agent / "config.json"),
        (orig_home / ".config" / "pike" / "config.json", xdg_pike / "config.json"),
        (orig_home / ".pi" / "agent" / "models.json", pike_agent / "models.json"),
        (orig_home / ".pi" / "agent" / "models.json", pi_agent / "models.json"),
        (orig_home / ".pi" / "agent" / "auth.json", pi_agent / "auth.json"),
    ):
        if src.is_file():
            shutil.copy2(src, dst)

    if protocol_override:
        prov_name = provider or PROVIDER
        model_name = model or MODEL
        pike_proto = _PI_TO_PIKE_PROTOCOL.get(protocol_override, protocol_override)
        pi_proto = _PIKE_TO_PI_PROTOCOL.get(protocol_override, protocol_override)

        for cfg_path in (pike_agent / "config.json", xdg_pike / "config.json"):
            if cfg_path.is_file():
                cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
                prov = (cfg.get("providers") or {}).get(prov_name)
                if isinstance(prov, dict):
                    prov["protocol"] = pike_proto
                    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")

        for models_path in (pi_agent / "models.json", pike_agent / "models.json"):
            if models_path.is_file():
                models_cfg = json.loads(models_path.read_text(encoding="utf-8"))
                prov = (models_cfg.get("providers") or {}).get(prov_name)
                if isinstance(prov, dict):
                    matched_model = False
                    for m in prov.get("models") or []:
                        if isinstance(m, dict) and m.get("id") == model_name:
                            m["api"] = pi_proto
                            matched_model = True
                    if not matched_model:
                        prov["api"] = pi_proto
                    models_path.write_text(json.dumps(models_cfg, indent=2) + "\n", encoding="utf-8")


def main(argv=None) -> None:
    global TMP_ROOT, FIXTURES_DIR, SESSIONS_DIR, PROTOCOL_OVERRIDE
    args = parse_args(argv)
    PROTOCOL_OVERRIDE = args.protocol or None
    apply_common_args(sys.modules[__name__], args, work_repo=True)
    orig_home = Path.home()
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-tools-")
    FIXTURES_DIR = TMP_ROOT / "fixtures"
    SESSIONS_DIR = TMP_ROOT / "sessions"
    for name in ("pike-agent", "pi-agent"):
        (TMP_ROOT / name).mkdir(parents=True, exist_ok=True)
    if args.only != "l1":
        seed_isolated_provider_configs(
            orig_home,
            TMP_ROOT,
            provider=PROVIDER,
            model=MODEL,
            protocol_override=PROTOCOL_OVERRIDE,
        )
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    try:
        summary_path = OUT_DIR / "summary.json"
        if summary_path.exists():
            summary = json.loads(summary_path.read_text(encoding="utf-8"))
        else:
            summary = {}
        summary["env"] = get_env_info()
        if args.only in ("all", "l1"):
            summary["L1"] = run_l1(repeats=3)
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        if args.only in ("all", "t1"):
            summary["T1"] = run_t1()
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        if args.only in ("all", "c1", "codemode"):
            summary["C1"] = run_c1()
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        if args.only in ("all", "c2", "codemode"):
            summary["C2"] = run_c2()
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        if args.only in ("all", "c3", "codemode"):
            summary["C3"] = run_c3()
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        if args.only in ("all", "c4", "codemode"):
            summary["C4"] = run_c4()
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        codemode_scenarios = {k: summary[k] for k in ("C1", "C2", "C3") if k in summary}
        if codemode_scenarios:
            summary["codemode_trigger_rates"] = summarize_codemode_trigger_rates(codemode_scenarios)
            summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        print(f"[DONE] Saved summary to {summary_path}", flush=True)
    finally:
        shutil.rmtree(TMP_ROOT, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
