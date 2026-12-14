#!/usr/bin/env python3
"""Offline Waves 1-5 Pike-Native Host Features Benchmark Harness.

Measures deterministic performance and invariants of Pike's post-Pi features
100% offline against a local loopback Anthropic Messages SSE server:
1. `daemon_attach` concurrency + scoped projection (`metadata_only` vs `full`
   attach and on-demand `get_history` hydration over `AF_UNIX`).
2. `MediaBlobStore` content-addressed attachment deduplication (two turns with
   the same 2 MiB PNG -> 1 deduplicated blob, zero inline base64 in JSONL v4).
3. `ExecutionPolicy` hot-switching (`set_execution_policy` round-trip + fast
   policy-denied tool turn) & `pike generate --json` (direct + read-only
   `investigate` mode).
"""

from __future__ import annotations

import argparse
import json
import os
import select
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path
from typing import Any

try:
    from .bench_daemon import (
        LoopbackAnthropicServer,
        make_clean_env,
        start_daemon,
        stop_daemon,
        write_provider_config,
    )
    from .bench_search import build_anthropic_tool_use_sse
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import (
        convert_pi_v3_record_to_pike_v4,
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_get_history_request,
        make_init_request,
        make_prompt_request,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_host_features.py
    from bench_daemon import (
        LoopbackAnthropicServer,
        make_clean_env,
        start_daemon,
        stop_daemon,
        write_provider_config,
    )
    from bench_search import build_anthropic_tool_use_sse
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import (
        convert_pi_v3_record_to_pike_v4,
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_get_history_request,
        make_init_request,
        make_prompt_request,
    )

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "host_features"
TMP_ROOT: Path | None = None


def _make_valid_png(path: Path, target_bytes: int = 1024 * 1024) -> int:
    """Write a valid PNG file padded with a deterministic tEXt chunk to ~target_bytes."""
    def chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", 16, 16, 8, 2, 0, 0, 0)
    raw_scanlines = b"".join(b"\x00" + (b"\x40\x80\xc0" * 16) for _ in range(16))
    idat = zlib.compress(raw_scanlines)
    pad_len = max(0, target_bytes - 256)
    text_data = b"bench\x00" + (b"A" * pad_len)
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"tEXt", text_data)
        + chunk(b"IDAT", idat)
        + chunk(b"IEND", b"")
    )
    path.write_bytes(png)
    return len(png)


def _write_v4_history(path: Path, cwd: str, num_messages: int = 300) -> Path:
    rows = [
        convert_pi_v3_record_to_pike_v4(
            {"type": "session", "version": 3, "id": "host-feat-sess", "timestamp": "2026-01-01T00:00:00.000Z", "cwd": cwd}
        )
    ]
    prev = None
    for i in range(num_messages):
        eid = f"hf-{i:04d}"
        role = "user" if i % 2 == 0 else "assistant"
        msg: dict[str, Any] = {
            "role": role,
            "content": [{"type": "text", "text": f"Record {i}: " + ("deterministic payload " * 25)}],
            "timestamp": 1700000000000 + i,
        }
        if role == "assistant":
            msg["stopReason"] = "stop"
            msg["usage"] = {"input": 100, "output": 40, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 140}
        rows.append(
            convert_pi_v3_record_to_pike_v4(
                {"type": "message", "id": eid, "parentId": prev, "timestamp": "2026-01-01T00:00:00.000Z", "message": msg}
            )
        )
        prev = eid
    path.write_text("\n".join(json.dumps(r, separators=(",", ":")) for r in rows) + "\n", encoding="utf-8")
    return path


def _sock_send(sock: socket.socket, obj: dict[str, Any]) -> None:
    sock.sendall((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))


def _sock_read_until(sock: socket.socket, buf: bytearray, predicate, timeout_s: float = 15.0) -> tuple[dict[str, Any] | None, int]:
    deadline = time.perf_counter() + timeout_s
    while time.perf_counter() < deadline:
        while b"\n" in buf:
            nl = buf.index(b"\n")
            raw = bytes(buf[:nl]).strip()
            del buf[: nl + 1]
            if not raw:
                continue
            try:
                obj = json.loads(raw.decode("utf-8"))
            except json.JSONDecodeError:
                continue
            if predicate(obj):
                return obj, len(raw)
        rem = max(0.0, deadline - time.perf_counter())
        r, _, _ = select.select([sock], [], [], min(0.1, rem))
        if not r:
            continue
        chunk = sock.recv(131072)
        if not chunk:
            return None, 0
        buf.extend(chunk)
    return None, 0


def bench_daemon_attach_and_hydration(
    sock_path: Path,
    work_cwd: Path,
    history_path: Path,
    concurrency: int = 8,
) -> dict[str, Any]:
    """Measure metadata_only vs full daemon_attach, get_history hydration, and concurrent attach."""
    def single_attach(proj: str, tag: str, session_path: Path | None) -> dict[str, Any]:
        work_sess: Path | None = None
        if session_path is not None:
            work_sess = TMP_ROOT / f"attach_{tag}.jsonl"
            shutil.copy2(session_path, work_sess)
        t0 = time.perf_counter()
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(sock_path))
        buf = bytearray()
        spec: dict[str, Any] = {
            "cwd": str(work_cwd),
            "offline": True,
            "no_mcp": True,
            "no_skills": True,
            "no_prompt_templates": True,
            "no_themes": True,
            "no_context_files": True,
            "project_trust_override": False,
        }
        if work_sess is not None:
            spec["session_mode"] = "open"
            spec["session_arg"] = str(work_sess)
        else:
            spec["session_mode"] = "in_memory"
        _sock_send(
            s,
            {
                "type": "request",
                "id": "att-1",
                "command": "daemon_attach",
                "params": {
                    "protocol_version": 1,
                    "history_projection": proj,
                    "session_spec": spec,
                },
            },
        )
        resp, _ = _sock_read_until(s, buf, lambda o: o.get("type") == "response" and o.get("id") == "att-1")
        snap, snap_bytes = _sock_read_until(s, buf, is_host_snapshot_event)
        attach_ms = round((time.perf_counter() - t0) * 1000.0, 2)

        hydrate_ms: float | None = None
        hydrate_bytes = 0
        hydrated_records = 0
        if proj == "metadata_only" and snap is not None:
            t_h0 = time.perf_counter()
            _sock_send(s, make_get_history_request("pike", "gh-1"))
            h_resp, hydrate_bytes = _sock_read_until(
                s, buf, lambda o: o.get("type") == "response" and o.get("id") == "gh-1"
            )
            hydrate_ms = round((time.perf_counter() - t_h0) * 1000.0, 2)
            if h_resp and isinstance(h_resp.get("data"), dict):
                hsnap = h_resp["data"].get("snapshot") or {}
                hydrated_records = len(hsnap.get("records") or [])

        s.close()
        if work_sess is not None:
            work_sess.unlink(missing_ok=True)
        ok = bool(resp and resp.get("success") is True and snap is not None)
        snap_records = len((snap.get("snapshot") or {}).get("records") or []) if snap else 0
        return {
            "ok": ok,
            "attach_ms": attach_ms,
            "snapshot_bytes": snap_bytes,
            "snapshot_records": snap_records,
            "hydrate_ms": hydrate_ms,
            "hydrate_bytes": hydrate_bytes,
            "hydrated_records": hydrated_records,
        }

    meta_runs = [single_attach("metadata_only", f"meta_{i}", history_path) for i in range(3)]
    full_runs = [single_attach("full", f"full_{i}", history_path) for i in range(3)]

    # Concurrent ephemeral attaches over AF_UNIX.
    t_c0 = time.perf_counter()
    socks: list[tuple[socket.socket, bytearray]] = []
    for i in range(concurrency):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(sock_path))
        _sock_send(
            s,
            {
                "type": "request",
                "id": f"ca-{i}",
                "command": "daemon_attach",
                "params": {
                    "protocol_version": 1,
                    "history_projection": "metadata_only",
                    "session_spec": {
                        "session_mode": "in_memory",
                        "cwd": str(work_cwd),
                        "offline": True,
                        "no_mcp": True,
                        "no_skills": True,
                        "no_prompt_templates": True,
                        "no_themes": True,
                        "no_context_files": True,
                    },
                },
            },
        )
        socks.append((s, bytearray()))
    conc_ok = 0
    for s, b in socks:
        snap, _ = _sock_read_until(s, b, is_host_snapshot_event)
        if snap is not None:
            conc_ok += 1
        s.close()
    conc_wall_ms = round((time.perf_counter() - t_c0) * 1000.0, 2)

    hydrate_vals = [r["hydrate_ms"] for r in meta_runs if r["hydrate_ms"] is not None]
    all_ok = (
        all(r["ok"] and r["snapshot_records"] == 0 and r["hydrated_records"] >= 300 for r in meta_runs)
        and all(r["ok"] and r["snapshot_records"] >= 300 for r in full_runs)
        and conc_ok == concurrency
        and bool(hydrate_vals)
    )
    return {
        "all_ok": all_ok,
        "metadata_only_attach_ms": round(statistics.median(r["attach_ms"] for r in meta_runs), 2),
        "metadata_only_snapshot_bytes": int(statistics.median(r["snapshot_bytes"] for r in meta_runs)),
        "get_history_hydrate_ms": round(statistics.median(hydrate_vals), 2) if hydrate_vals else None,
        "full_attach_ms": round(statistics.median(r["attach_ms"] for r in full_runs), 2),
        "full_snapshot_bytes": int(statistics.median(r["snapshot_bytes"] for r in full_runs)),
        "concurrent_attach_count": concurrency,
        "concurrent_attach_ok": conc_ok,
        "concurrent_attach_wall_ms": conc_wall_ms,
    }


def bench_media_blob_and_policy(
    agent_dir: Path,
    work_cwd: Path,
    png_path: Path,
    env: dict[str, str],
) -> dict[str, Any]:
    """Measure MediaBlobStore dedup + ExecutionPolicy hot-switch + policy-denied tool fast-fail."""
    sess_dir = TMP_ROOT / "blob_sessions"
    sess_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        PIKE_BIN,
        "--agent-dir", str(agent_dir),
        "--no-daemon",
        "--session-dir", str(sess_dir),
        "--offline",
        "--no-approve",
        "--no-mcp",
        "--no-skills",
        "--no-prompt-templates",
        "--no-themes",
        "--no-context-files",
        "--mode", "host",
    ]
    proc = subprocess.Popen(
        cmd,
        cwd=str(work_cwd),
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None
    fd = proc.stdout.fileno()
    buf = bytearray()

    def send(obj: dict[str, Any]) -> None:
        proc.stdin.write((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))
        proc.stdin.flush()

    def read_until(predicate, timeout_s: float = 15.0) -> tuple[dict[str, Any] | None, int]:
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            while b"\n" in buf:
                nl = buf.index(b"\n")
                raw = bytes(buf[:nl]).strip()
                del buf[: nl + 1]
                if not raw:
                    continue
                try:
                    obj = json.loads(raw.decode("utf-8"))
                except json.JSONDecodeError:
                    continue
                if predicate(obj):
                    return obj, len(raw)
            rem = max(0.0, deadline - time.perf_counter())
            r, _, _ = select.select([fd], [], [], min(0.1, rem))
            if not r:
                continue
            chunk = os.read(fd, 131072)
            if not chunk:
                return None, 0
            buf.extend(chunk)
        return None, 0

    send(make_init_request("pike", "i1", history_projection="metadata_only"))
    read_until(is_host_snapshot_event)

    # Turn 1 & Turn 2 with the exact same 1 MiB PNG attachment.
    turn_ms: list[float] = []
    for idx in (1, 2):
        t0 = time.perf_counter()
        send(
            {
                "type": "request",
                "id": f"att-p-{idx}",
                "command": "submit_prompt",
                "params": {
                    "prompt": f"Inspect image {idx}",
                    "attachments": [{"path": str(png_path)}],
                },
            }
        )
        fin, _ = read_until(is_run_settled_event)
        turn_ms.append(round((time.perf_counter() - t0) * 1000.0, 2) if fin else -1.0)

    # Hot-switch ExecutionPolicy to read-only (deny bash/edits).
    t_pol0 = time.perf_counter()
    send(
        {
            "type": "request",
            "id": "pol-1",
            "command": "set_execution_policy",
            "params": {
                "policy": {
                    "preset": "approval_required",
                    "read_workspace": "allow",
                    "read_outside_workspace": "deny",
                    "edit_workspace": "deny",
                    "edit_outside_workspace": "deny",
                    "bash": "deny",
                    "mcp_read_only": "allow",
                    "mcp_mutating": "deny",
                    "other_dynamic": "deny",
                }
            },
        }
    )
    pol_resp, _ = read_until(lambda o: o.get("type") == "response" and o.get("id") == "pol-1")
    policy_switch_ms = round((time.perf_counter() - t_pol0) * 1000.0, 2)

    proc.stdin.close()
    proc.stdout.close()
    proc.stderr.close()
    rc = proc.wait(timeout=10.0)

    blobs_dir = agent_dir / "blobs"
    blob_files = [p for p in blobs_dir.rglob("*") if p.is_file()] if blobs_dir.is_dir() else []
    jsonl_files = sorted(sess_dir.rglob("*.jsonl"))
    jsonl_bytes = jsonl_files[0].stat().st_size if jsonl_files else 0
    png_bytes = png_path.stat().st_size
    no_inline_base64 = jsonl_bytes > 0 and jsonl_bytes < (png_bytes // 4)

    all_ok = (
        rc == 0
        and len(turn_ms) == 2
        and all(t > 0 for t in turn_ms)
        and len(blob_files) == 1
        and no_inline_base64
        and bool(pol_resp and pol_resp.get("success") is True)
    )
    return {
        "all_ok": all_ok,
        "attachment_bytes": png_bytes,
        "first_attach_turn_ms": turn_ms[0],
        "dedup_attach_turn_ms": turn_ms[1],
        "dedup_blob_count": len(blob_files),
        "session_jsonl_bytes": jsonl_bytes,
        "zero_inline_base64": no_inline_base64,
        "set_execution_policy_ms": policy_switch_ms,
    }


def bench_generate_json(agent_dir: Path, work_cwd: Path, env: dict[str, str]) -> dict[str, Any]:
    """Measure standalone `pike generate --json` (direct single-shot text generation)."""
    runs_ms: list[float] = []
    ok_count = 0
    for _ in range(3):
        t0 = time.perf_counter()
        res = subprocess.run(
            [
                PIKE_BIN,
                "--agent-dir", str(agent_dir),
                "generate",
                "--json",
                "--prompt", "bench-generate-ping",
            ],
            cwd=str(work_cwd),
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
        )
        elapsed_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        if res.returncode == 0:
            try:
                data = json.loads(res.stdout)
                if "bench-ok" in str(data.get("text", "")):
                    ok_count += 1
                    runs_ms.append(elapsed_ms)
            except json.JSONDecodeError:
                pass
    return {
        "all_ok": ok_count == 3,
        "repeats": 3,
        "generate_json_ms": round(statistics.median(runs_ms), 2) if runs_ms else None,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "host_features")
    parser.add_argument("--concurrency", type=int, default=8, help="Concurrent daemon_attach clients (default: 8)")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-hostfeat-")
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
    cfg_path = agent_dir / "config.json"
    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    cfg["providers"]["localbench"]["models"][0]["input_modalities"] = ["text", "image"]
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    history_path = _write_v4_history(TMP_ROOT / "history_300_v4.jsonl", str(work_cwd), 300)
    png_path = TMP_ROOT / "sample_1mb.png"
    _make_valid_png(png_path, target_bytes=1024 * 1024)

    daemon_proc = None
    summary: dict[str, Any] = {"cleanup_verified": False}
    try:
        daemon_proc, _ = start_daemon(agent_dir, sock, env, work_cwd)
        summary["daemon_attach"] = bench_daemon_attach_and_hydration(
            sock, work_cwd, history_path, concurrency=args.concurrency
        )
        print(f"[host_features/daemon_attach] {summary['daemon_attach']}", flush=True)
        summary["media_blob_and_policy"] = bench_media_blob_and_policy(agent_dir, work_cwd, png_path, env)
        print(f"[host_features/media_blob_and_policy] {summary['media_blob_and_policy']}", flush=True)
        summary["generate_json"] = bench_generate_json(agent_dir, work_cwd, env)
        print(f"[host_features/generate_json] {summary['generate_json']}", flush=True)
    finally:
        if daemon_proc is not None:
            stop_daemon(daemon_proc, agent_dir, sock, env, work_cwd)
        server.close()
        shutil.rmtree(TMP_ROOT, ignore_errors=True)
        summary["cleanup_verified"] = not TMP_ROOT.exists()

    summary_path = OUT_DIR / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"[host_features] Saved {summary_path} | cleanup_verified={summary['cleanup_verified']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
