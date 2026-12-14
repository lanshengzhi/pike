#!/usr/bin/env python3
"""Offline Cold vs --daemon Warm-Start Benchmark Harness.

Measures 100% offline, deterministic end-to-end readiness latency and PSS for
Pike headless modes (`-p`, `--mode json`, `--mode host`) against a local
loopback HTTP/1.1 Anthropic Messages SSE server:
  - cold: local execution with `--no-daemon`
  - daemon_warm: routed through a live `pike daemon start` Resident Daemon via
    `--daemon=on --daemon-socket <sock> --daemon-key <key>` (zero bypass)

Completely isolated under a fresh `/tmp/pike-bench-daemon-*` directory that is
removed unconditionally in `finally`.
"""

from __future__ import annotations

import argparse
import http.server
import json
import os
import select
import shutil
import socket
import socketserver
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable

try:
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import (
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_init_request,
        make_prompt_request,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_daemon.py
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import (
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_init_request,
        make_prompt_request,
    )

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "daemon"
TMP_ROOT: Path | None = None

_CLEAN_UNSET_ENV = (
    "ANTHROPIC_API_KEY",
    "OPENAI_API_KEY",
    "GEMINI_API_KEY",
    "GOOGLE_API_KEY",
    "OPENROUTER_API_KEY",
    "PIKE_PROVIDER",
    "PIKE_MODEL",
    "PIKE_OFFLINE",
    "PIKE_MCP_CONFIG",
    "PIKE_MOCK_SSE",
    "PIKE_MOCK_SSE_DIR",
    "PIKE_TRACE",
    "PIKE_DAEMON",
    "PIKE_DAEMON_SOCKET",
    "ALL_PROXY",
    "HTTP_PROXY",
    "HTTPS_PROXY",
    "all_proxy",
    "http_proxy",
    "https_proxy",
)


def build_anthropic_text_sse(text: str = "bench-ok", stop_reason: str = "end_turn") -> bytes:
    """Build deterministic Anthropic Messages SSE frames for a single text reply."""
    events = [
        ("message_start", {"type": "message_start", "message": {"usage": {"input_tokens": 17}}}),
        ("content_block_start", {"type": "content_block_start", "index": 0,
                                 "content_block": {"type": "text", "text": ""}}),
        ("content_block_delta", {"type": "content_block_delta", "index": 0,
                                 "delta": {"type": "text_delta", "text": text}}),
        ("content_block_stop", {"type": "content_block_stop", "index": 0}),
        ("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop_reason},
                           "usage": {"output_tokens": 9}}),
        ("message_stop", {"type": "message_stop"}),
    ]
    parts = [f"event: {ev}\ndata: {json.dumps(data, separators=(',', ':'))}\n\n" for ev, data in events]
    return "".join(parts).encode("utf-8")


class _ThreadingHttpServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class LoopbackAnthropicServer:
    """Deterministic HTTP/1.1 loopback SSE server on 127.0.0.1:<ephemeral>."""

    def __init__(self, responder: Callable[[dict[str, Any]], bytes] | None = None):
        default_payload = build_anthropic_text_sse("bench-ok")
        self._responder = responder or (lambda _req: default_payload)
        self._lock = threading.Lock()
        self.request_count = 0
        self.connection_count = 0

        owner = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            disable_nagle_algorithm = True

            def setup(self) -> None:
                super().setup()
                self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                with owner._lock:
                    owner.connection_count += 1

            def log_message(self, fmt: str, *args: Any) -> None:
                return

            def do_POST(self) -> None:  # noqa: N802
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length > 0 else b"{}"
                try:
                    req_obj = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    req_obj = {}
                with owner._lock:
                    owner.request_count += 1
                payload = owner._responder(req_obj)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(payload)
                self.wfile.flush()

        self._server = _ThreadingHttpServer(("127.0.0.1", 0), Handler)
        self.port = int(self._server.server_address[1])
        self.base_url = f"http://127.0.0.1:{self.port}"
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=2.0)


def read_proc_pss_kb(pid: int) -> int | None:
    try:
        with open(f"/proc/{pid}/smaps_rollup", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("Pss:"):
                    return int(line.split()[1])
    except OSError:
        return None
    return None


class FastPssSampler:
    """High-frequency `/proc/<pid>/smaps_rollup` sampler for short-lived processes."""

    def __init__(self, pid: int, interval_s: float = 0.0005):
        self.pid = pid
        self.interval_s = interval_s
        self.pss_samples_kb: list[int] = []
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._sample_once()
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=2.0)

    def _sample_once(self) -> None:
        pss = read_proc_pss_kb(self.pid)
        if pss is not None:
            self.pss_samples_kb.append(pss)

    def _run(self) -> None:
        while not self._stop.is_set():
            self._sample_once()
            self._stop.wait(self.interval_s)

    def peak_pss_mb(self) -> float | None:
        if not self.pss_samples_kb:
            return None
        return round(max(self.pss_samples_kb) / 1024.0, 2)


def make_clean_env(agent_dir: Path) -> dict[str, str]:
    env = dict(os.environ)
    for k in _CLEAN_UNSET_ENV:
        env.pop(k, None)
    resolved = str(agent_dir.resolve())
    env["PIKE_AGENT_DIR"] = resolved
    env["PIKE_CONFIG_DIR"] = resolved
    env["PIKE_DATA_DIR"] = resolved
    env["PIKE_STATE_DIR"] = resolved
    return env


def write_provider_config(agent_dir: Path, base_url: str) -> None:
    agent_dir.mkdir(parents=True, exist_ok=True)
    cfg = {
        "default_model": "localbench/bench-model",
        "providers": {
            "localbench": {
                "protocol": "anthropic_messages",
                "base_url": base_url,
                "models": [
                    {
                        "id": "bench-model",
                        "name": "Bench Model",
                        "context_window": 128000,
                        "max_output_tokens": 4096,
                        "input_modalities": ["text"],
                    }
                ],
            }
        },
    }
    (agent_dir / "config.json").write_text(json.dumps(cfg, indent=2), encoding="utf-8")


def _base_pike_args(agent_dir: Path) -> list[str]:
    return [
        PIKE_BIN,
        "--agent-dir", str(agent_dir),
        "--offline",
        "--no-mcp",
        "--no-tools",
        "--no-context-files",
        "--no-skills",
        "--no-prompt-templates",
        "--no-themes",
    ]


def daemon_status(agent_dir: Path, sock: Path, env: dict[str, str], cwd: Path) -> dict[str, Any] | None:
    proc = subprocess.run(
        [PIKE_BIN, "--agent-dir", str(agent_dir), "daemon", "status", "--socket", str(sock), "--json"],
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=5.0,
    )
    if proc.returncode != 0:
        return None
    try:
        doc = json.loads(proc.stdout)
    except json.JSONDecodeError:
        return None
    if not doc.get("success"):
        return None
    return doc.get("data")


def start_daemon(agent_dir: Path, sock: Path, env: dict[str, str], cwd: Path) -> tuple[subprocess.Popen[bytes], int]:
    cmd = [
        PIKE_BIN,
        "--agent-dir", str(agent_dir),
        "daemon", "start",
        "--socket", str(sock),
        "--offline",
        "--provider", "localbench",
        "--model", "localbench/bench-model",
        "--no-mcp",
        "--no-tools",
        "--no-context-files",
        "--no-skills",
        "--no-prompt-templates",
        "--no-themes",
    ]
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd),
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    deadline = time.perf_counter() + 10.0
    while time.perf_counter() < deadline:
        if proc.poll() is not None:
            err = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
            raise RuntimeError(f"daemon exited early (rc={proc.returncode}): {err}")
        if sock.exists():
            st = daemon_status(agent_dir, sock, env, cwd)
            if st is not None and isinstance(st.get("pid"), int):
                return proc, int(st["pid"])
        time.sleep(0.01)
    proc.terminate()
    raise RuntimeError("timed out waiting for pike daemon socket")


def stop_daemon(proc: subprocess.Popen[bytes], agent_dir: Path, sock: Path, env: dict[str, str], cwd: Path) -> None:
    if proc.poll() is None:
        try:
            subprocess.run(
                [PIKE_BIN, "--agent-dir", str(agent_dir), "daemon", "stop", "--socket", str(sock)],
                cwd=str(cwd),
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5.0,
            )
            proc.wait(timeout=5.0)
        except (subprocess.SubprocessError, OSError):
            proc.terminate()
            try:
                proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2.0)
    if proc.stderr:
        proc.stderr.close()


def _wait4_reap(proc: subprocess.Popen[bytes]) -> tuple[int, int]:
    """Reap child via wait4 to collect exact Linux peak RSS (KiB)."""
    _, status, rusage = os.wait4(proc.pid, 0)
    rc = os.waitstatus_to_exitcode(status)
    proc.returncode = rc
    return rc, int(rusage.ru_maxrss)


def run_print_once(
    *,
    agent_dir: Path,
    cwd: Path,
    env: dict[str, str],
    warm: bool,
    sock: Path | None = None,
    daemon_key: str | None = None,
    daemon_pid: int | None = None,
) -> dict[str, Any]:
    cmd = _base_pike_args(agent_dir)
    if warm:
        assert sock is not None and daemon_key is not None
        cmd.extend(["--daemon=on", "--daemon-socket", str(sock), "--daemon-key", daemon_key])
    else:
        cmd.append("--no-daemon")
    cmd.extend(["--no-session", "-p", "bench-ping"])

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd),
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    sampler = FastPssSampler(proc.pid)
    sampler.start()
    out_bytes = proc.stdout.read() if proc.stdout else b""
    err_bytes = proc.stderr.read() if proc.stderr else b""
    if proc.stdout:
        proc.stdout.close()
    if proc.stderr:
        proc.stderr.close()
    rc, maxrss_kb = _wait4_reap(proc)
    end_to_end_ms = round((time.perf_counter() - t0) * 1000.0, 2)
    sampler.stop()

    out_text = out_bytes.decode("utf-8", errors="replace")
    ok = (rc == 0) and ("bench-ok" in out_text)
    peak_rss_mb = round(maxrss_kb / 1024.0, 2)
    pss_mb = sampler.peak_pss_mb()
    if pss_mb is None:
        # Process finished faster than /proc/<pid>/smaps_rollup could be read.
        pss_mb = peak_rss_mb

    rec: dict[str, Any] = {
        "ok": ok,
        "rc": rc,
        "end_to_end_ms": end_to_end_ms,
        "stderr_len": len(err_bytes),
    }
    if warm:
        d_pss = read_proc_pss_kb(daemon_pid) if daemon_pid is not None else None
        rec["client_peak_pss_mb"] = pss_mb
        rec["daemon_pss_mb"] = round(d_pss / 1024.0, 2) if d_pss is not None else None
        if rec["daemon_pss_mb"] is None:
            rec["ok"] = False
    else:
        rec["peak_pss_mb"] = pss_mb
    return rec


def run_json_once(
    *,
    agent_dir: Path,
    cwd: Path,
    env: dict[str, str],
    warm: bool,
    sock: Path | None = None,
    daemon_key: str | None = None,
    daemon_pid: int | None = None,
) -> dict[str, Any]:
    cmd = _base_pike_args(agent_dir)
    if warm:
        assert sock is not None and daemon_key is not None
        cmd.extend(["--daemon=on", "--daemon-socket", str(sock), "--daemon-key", daemon_key])
    else:
        cmd.append("--no-daemon")
    cmd.extend(["--no-session", "--mode", "json", "bench-ping"])

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd),
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    sampler = FastPssSampler(proc.pid)
    sampler.start()

    first_event_ms: float | None = None
    saw_settled = False
    saw_text = False
    assert proc.stdout is not None
    fd = proc.stdout.fileno()
    buf = b""
    deadline = t0 + 15.0
    while time.perf_counter() < deadline:
        ready, _, _ = select.select([fd], [], [], 0.2)
        if not ready:
            if proc.poll() is not None:
                break
            continue
        chunk = os.read(fd, 65536)
        if not chunk:
            break
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if not line:
                continue
            if first_event_ms is None:
                first_event_ms = round((time.perf_counter() - t0) * 1000.0, 2)
            try:
                ev = json.loads(line.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                continue
            if is_run_settled_event(ev):
                saw_settled = True
            patch = host_patch(ev)
            if patch is not None:
                pkind = patch.get("kind")
                if pkind == "assistant_text_delta" and "bench-ok" in str(patch.get("text", "")):
                    saw_text = True
                elif pkind == "record_appended":
                    rec = patch.get("record") or {}
                    if rec.get("type") == "assistant" and "bench-ok" in str(rec.get("text", "")):
                        saw_text = True
            elif ev.get("type") == "message_update":
                ame = ev.get("assistantMessageEvent") or {}
                if ame.get("type") == "text_delta" and "bench-ok" in str(ame.get("delta", "")):
                    saw_text = True

    err_bytes = proc.stderr.read() if proc.stderr else b""
    proc.stdout.close()
    if proc.stderr:
        proc.stderr.close()
    rc, maxrss_kb = _wait4_reap(proc)
    end_to_end_ms = round((time.perf_counter() - t0) * 1000.0, 2)
    sampler.stop()

    ok = (rc == 0) and saw_settled and saw_text and (first_event_ms is not None)
    peak_rss_mb = round(maxrss_kb / 1024.0, 2)
    pss_mb = sampler.peak_pss_mb()
    if pss_mb is None:
        pss_mb = peak_rss_mb

    rec: dict[str, Any] = {
        "ok": ok,
        "rc": rc,
        "first_event_ms": first_event_ms,
        "end_to_end_ms": end_to_end_ms,
        "stderr_len": len(err_bytes),
    }
    if warm:
        d_pss = read_proc_pss_kb(daemon_pid) if daemon_pid is not None else None
        rec["client_peak_pss_mb"] = pss_mb
        rec["daemon_pss_mb"] = round(d_pss / 1024.0, 2) if d_pss is not None else None
        if rec["daemon_pss_mb"] is None:
            rec["ok"] = False
    else:
        rec["peak_pss_mb"] = pss_mb
    return rec


def _read_ndjson_until(
    fd: int,
    buf: bytearray,
    predicate: Callable[[dict[str, Any]], bool],
    timeout_s: float = 15.0,
) -> tuple[bool, float]:
    deadline = time.perf_counter() + timeout_s
    while time.perf_counter() < deadline:
        while b"\n" in buf:
            nl = buf.index(b"\n")
            raw_line = bytes(buf[:nl]).strip()
            del buf[: nl + 1]
            if not raw_line:
                continue
            try:
                obj = json.loads(raw_line.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                continue
            if predicate(obj):
                return True, time.perf_counter()
        remaining = max(0.0, deadline - time.perf_counter())
        ready, _, _ = select.select([fd], [], [], min(0.1, remaining))
        if not ready:
            continue
        chunk = os.read(fd, 65536)
        if not chunk:
            return False, time.perf_counter()
        buf.extend(chunk)
    return False, time.perf_counter()


def run_host_once(
    *,
    agent_dir: Path,
    cwd: Path,
    env: dict[str, str],
    warm: bool,
    sock: Path | None = None,
    daemon_key: str | None = None,
    daemon_pid: int | None = None,
) -> dict[str, Any]:
    cmd = _base_pike_args(agent_dir)
    if warm:
        assert sock is not None and daemon_key is not None
        cmd.extend(["--daemon=on", "--daemon-socket", str(sock), "--daemon-key", daemon_key])
    else:
        cmd.append("--no-daemon")
    cmd.extend(["--no-session", "--mode", "host"])

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd),
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert proc.stdin is not None and proc.stdout is not None
    fd = proc.stdout.fileno()
    buf = bytearray()

    init_req = make_init_request("pike", "init-1", history_projection="metadata_only")
    proc.stdin.write((json.dumps(init_req, separators=(",", ":")) + "\n").encode("utf-8"))
    proc.stdin.flush()
    got_init_resp, _ = _read_ndjson_until(
        fd,
        buf,
        lambda o: o.get("type") == "response" and o.get("id") == "init-1" and o.get("success") is True,
    )
    got_state = False
    t_ready = t0
    if got_init_resp:
        got_state, t_ready = _read_ndjson_until(fd, buf, is_host_snapshot_event)
    ready_ms = round((t_ready - t0) * 1000.0, 2) if got_state else None
    client_pss_kb = read_proc_pss_kb(proc.pid) if got_state else None

    got_settled = False
    end_to_end_ms: float | None = None
    if got_state:
        prompt_req = make_prompt_request("pike", "p-1", "bench-ping")
        proc.stdin.write((json.dumps(prompt_req, separators=(",", ":")) + "\n").encode("utf-8"))
        proc.stdin.flush()
        got_settled, t_settled = _read_ndjson_until(fd, buf, is_run_settled_event)
        if got_settled:
            end_to_end_ms = round((t_settled - t0) * 1000.0, 2)
            post_pss = read_proc_pss_kb(proc.pid)
            if post_pss is not None:
                client_pss_kb = max(client_pss_kb or 0, post_pss)

    d_pss_kb = read_proc_pss_kb(daemon_pid) if (warm and daemon_pid is not None) else None

    try:
        proc.stdin.close()
    except OSError:
        pass
    err_bytes = proc.stderr.read() if proc.stderr else b""
    proc.stdout.close()
    if proc.stderr:
        proc.stderr.close()
    rc, maxrss_kb = _wait4_reap(proc)

    pss_mb = round(client_pss_kb / 1024.0, 2) if client_pss_kb is not None else round(maxrss_kb / 1024.0, 2)
    ok = (rc == 0) and got_state and got_settled

    rec: dict[str, Any] = {
        "ok": ok,
        "rc": rc,
        "ready_ms": ready_ms,
        "end_to_end_ms": end_to_end_ms,
        "stderr_len": len(err_bytes),
    }
    if warm:
        rec["client_pss_mb"] = pss_mb
        rec["daemon_pss_mb"] = round(d_pss_kb / 1024.0, 2) if d_pss_kb is not None else None
        if rec["daemon_pss_mb"] is None:
            rec["ok"] = False
    else:
        rec["steady_pss_mb"] = pss_mb
    return rec


run_rpc_once = run_host_once


def aggregate_mode_runs(runs: list[dict[str, Any]], metric_keys: tuple[str, ...]) -> dict[str, Any]:
    all_ok = bool(runs) and all(bool(r.get("ok")) for r in runs)
    median: dict[str, float | None] = {}
    for key in metric_keys:
        vals = [float(r[key]) for r in runs if isinstance(r.get(key), (int, float))]
        median[key] = round(statistics.median(vals), 2) if vals else None
        if median[key] is None:
            all_ok = False
    return {
        "repeats": len(runs),
        "all_ok": all_ok,
        "median": median,
        "runs": runs,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "daemon")
    parser.add_argument("--repeats", type=int, default=7, help="Measured iterations per mode (default: 7)")
    parser.add_argument("--warmup", type=int, default=2, help="Warmup iterations per mode (default: 2)")
    args = parser.parse_args(argv)
    if args.repeats < 1 or args.warmup < 0:
        parser.error("--repeats must be >= 1 and --warmup must be >= 0")
    return args


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-daemon-")
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    agent_dir = TMP_ROOT / "pike-agent"
    work_cwd = TMP_ROOT / "cwd"
    work_cwd.mkdir(parents=True, exist_ok=True)
    sock = TMP_ROOT / "daemon.sock"
    env = make_clean_env(agent_dir)

    server = LoopbackAnthropicServer()
    write_provider_config(agent_dir, server.base_url)

    daemon_proc: subprocess.Popen[bytes] | None = None
    summary: dict[str, Any] = {
        "modes": {},
        "daemon_verified": False,
        "cleanup_verified": False,
    }

    try:
        mode_specs = (
            (
                "print",
                run_print_once,
                ("end_to_end_ms", "peak_pss_mb"),
                ("end_to_end_ms", "client_peak_pss_mb", "daemon_pss_mb"),
                "bench-print",
            ),
            (
                "json",
                run_json_once,
                ("first_event_ms", "end_to_end_ms", "peak_pss_mb"),
                ("first_event_ms", "end_to_end_ms", "client_peak_pss_mb", "daemon_pss_mb"),
                "bench-json",
            ),
            (
                "host",
                run_host_once,
                ("ready_ms", "end_to_end_ms", "steady_pss_mb"),
                ("ready_ms", "end_to_end_ms", "client_pss_mb", "daemon_pss_mb"),
                "bench-host",
            ),
        )

        # Phase 1: measure all cold modes before starting the resident daemon so
        # shared text pages with a live daemon do not understate cold PSS.
        cold_results: dict[str, dict[str, Any]] = {}
        for mode_name, runner, cold_keys, _warm_keys, _dkey in mode_specs:
            for _ in range(args.warmup):
                runner(agent_dir=agent_dir, cwd=work_cwd, env=env, warm=False)
            cold_runs = [
                runner(agent_dir=agent_dir, cwd=work_cwd, env=env, warm=False)
                for _ in range(args.repeats)
            ]
            cold_results[mode_name] = aggregate_mode_runs(cold_runs, cold_keys)

        # Phase 2: start resident daemon and measure warm keyed routing.
        daemon_proc, daemon_pid = start_daemon(agent_dir, sock, env, work_cwd)
        st_before = daemon_status(agent_dir, sock, env, work_cwd) or {}
        reqs_before = int(st_before.get("requests_handled", 0))

        for mode_name, runner, _cold_keys, warm_keys, dkey in mode_specs:
            warm_setup = max(1, args.warmup)
            for _ in range(warm_setup):
                runner(
                    agent_dir=agent_dir,
                    cwd=work_cwd,
                    env=env,
                    warm=True,
                    sock=sock,
                    daemon_key=dkey,
                    daemon_pid=daemon_pid,
                )
            warm_runs = [
                runner(
                    agent_dir=agent_dir,
                    cwd=work_cwd,
                    env=env,
                    warm=True,
                    sock=sock,
                    daemon_key=dkey,
                    daemon_pid=daemon_pid,
                )
                for _ in range(args.repeats)
            ]
            cold_agg = cold_results[mode_name]
            warm_agg = aggregate_mode_runs(warm_runs, warm_keys)

            summary["modes"][mode_name] = {
                "cold": cold_agg,
                "daemon_warm": warm_agg,
            }
            print(
                f"[daemon/{mode_name}] cold={cold_agg['median']} (ok={cold_agg['all_ok']}) | "
                f"warm={warm_agg['median']} (ok={warm_agg['all_ok']})",
                flush=True,
            )

        st_after = daemon_status(agent_dir, sock, env, work_cwd) or {}
        reqs_after = int(st_after.get("requests_handled", 0))
        expected_min_warm_reqs = len(mode_specs) * (max(1, args.warmup) + args.repeats)
        summary["daemon_verified"] = (reqs_after - reqs_before) >= expected_min_warm_reqs
        if not summary["daemon_verified"]:
            for m in summary["modes"].values():
                m["daemon_warm"]["all_ok"] = False
    finally:
        if daemon_proc is not None:
            stop_daemon(daemon_proc, agent_dir, sock, env, work_cwd)
        server.close()
        shutil.rmtree(TMP_ROOT, ignore_errors=True)
        summary["cleanup_verified"] = not TMP_ROOT.exists()

    summary_path = OUT_DIR / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(
        f"[daemon] Saved {summary_path} | daemon_verified={summary['daemon_verified']} "
        f"| cleanup_verified={summary['cleanup_verified']}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
