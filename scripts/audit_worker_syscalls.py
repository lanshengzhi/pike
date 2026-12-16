#!/usr/bin/env python3
"""Audit the codemode worker's real syscall surface against its seccomp allowlist.

The worker installs a seccomp-bpf allowlist in `ApplyWorkerHardening()`. A gap
in that allowlist does not fail loudly: the guest script just gets `EPERM` on
one specific action, which is close to impossible to reproduce by hand. This
harness closes that gap from both ends:

1. Functional pass (always): spawn the real worker with the filter *enabled*
   and drive a scenario that exercises every codemode surface (JSON, console,
   text, image, store, nested tools, namespaces, discovery, failures). Any
   allowlist gap turns into a script error instead of a silent production bug.
2. Trace pass (when `strace` is available): respawn the worker with the filter
   disabled (`PIKE_CODEMODE_SECCOMP=off`, a diagnostic-only escape hatch),
   record every syscall issued *after* the filter would have been installed,
   and diff that set against the allowlist parsed from the source.

Exit code 0 means the allowlist covers everything the worker actually does.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import queue
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
WORKER_SOURCE = ROOT / "src" / "tools" / "CodemodeWorker.cpp"

ALLOWLIST_RE = re.compile(r"__NR_([A-Za-z0-9_]+)")
TRACE_LINE_RE = re.compile(r"^(?:\[pid\s+)?(\d+)\]?\s+([A-Za-z_][A-Za-z0-9_]*)\((.*)$")
SECCOMP_MARKER = "PR_SET_SECCOMP"

SCENARIO = r"""
const big = "x".repeat(1 << 15);
const parsed = JSON.parse(JSON.stringify({ big, nested: { a: [1, 2, 3] } }));
store("audit.big", parsed);
const loaded = load("audit.big");
store("audit.big");
console.log("console", loaded.nested.a.length);
text("text-out");
image({ image_url: "data:image/png;base64,iVBORw0KGgo=" });
const one = await tools.echo_one({ k: 1 });
const norm = await tools.ECHO_ONE({ k: 2 });
const ns = await tools.mcp.acme.get({ k: 3 });
const flat = await tools.mcp__acme__get({ k: 4 });
const listed = await api("acme");
let caught = "";
try { throw new Error("boom"); } catch (err) { caught = String(err.message); }
let tdz = "";
try { const api = 1; void api; throw new ReferenceError("api is not initialized"); }
catch (err) { tdz = String(err.message); }
const many = await batch([1, 2, 3], async (n) => (await tools.echo_one({ n })) + n, 2);
const all = await parallel([1, 2], 2);
return { one, norm, ns, flat, listed, caught, tdz, many, all, big: big.length,
         now: Date.now(), rnd: Math.random() };
"""


def parse_allowlist(text: str) -> frozenset[str]:
    """Return the syscall names the worker's BPF program lets through."""
    code_only = re.sub(r"//.*", "", text)
    return frozenset(ALLOWLIST_RE.findall(code_only))


def parse_trace(text: str, *, after_filter: bool) -> dict[int, set[str]]:
    """Map pid -> syscalls, optionally only those issued after worker hardening.

    With the filter disabled (trace mode) there is no `PR_SET_SECCOMP` line to
    anchor on, so the boundary is the worker's first read from stdin: hardening
    finishes before the worker blocks on its start frame.
    """
    seen: dict[int, set[str]] = {}
    armed: set[int] = set()
    for line in text.splitlines():
        match = TRACE_LINE_RE.match(line)
        if not match:
            continue
        pid, name, rest = int(match.group(1)), match.group(2), match.group(3)
        if after_filter:
            if SECCOMP_MARKER in rest:
                armed.add(pid)
                continue
            if pid not in armed:
                if name == "read" and rest.startswith("0,"):
                    armed.add(pid)
                else:
                    continue
        seen.setdefault(pid, set()).add(name)
    return seen


def start_frame(code: str) -> dict:
    return {
        "type": "start",
        "code": code,
        "timeout_ms": 30000,
        "memory_limit_bytes": 64 * 1024 * 1024,
        "max_stack_bytes": 1024 * 1024,
        "max_output_chars": 4 * 1024 * 1024,
        "max_output_items": 256,
        "max_tool_calls": 64,
        "persistent": False,
        "callable_tools": [
            {
                "raw_name": "echo_one",
                "js_name": "echo_one",
                "namespace_name": "builtin",
                "description": "audit echo",
                "exposure": "direct",
                "read_only": True,
            },
            {
                "raw_name": "mcp__acme__get",
                "js_name": "mcp__acme__get",
                "namespace_name": "mcp__acme",
                "description": "audit mcp echo",
                "exposure": "deferred",
                "read_only": True,
            },
        ],
        "initial_store": {},
        "workspace_env": {"cwd": str(ROOT), "is_git_repo": True, "top_entries": ["src"]},
        "pending_namespaces": [],
    }


def respond(frame: dict) -> dict | None:
    kind = frame.get("type")
    if kind == "tool_call":
        return {
            "type": "tool_result",
            "id": frame.get("call_id", 0),
            "ok": True,
            "is_json": False,
            "value": "ok",
        }
    if kind == "discover":
        value = "[]" if frame.get("action") == "api" else "{}"
        return {
            "type": "discover_result",
            "id": frame.get("request_id", 0),
            "ok": True,
            "is_json": True,
            "value": value,
        }
    return None


def drive(proc: subprocess.Popen, timeout: float) -> dict:
    """Run one start frame to completion; returns the worker's complete frame."""
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write((json.dumps(start_frame(SCENARIO)) + "\n").encode())
    proc.stdin.flush()

    frames: queue.Queue[str] = queue.Queue()

    def reader() -> None:
        for line in proc.stdout:  # type: ignore[union-attr]
            frames.put(line.decode("utf-8", "replace").strip())

    thread = threading.Thread(target=reader, daemon=True)
    thread.start()

    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("codemode worker did not finish within the deadline")
        try:
            line = frames.get(timeout=min(remaining, 0.5))
        except queue.Empty:
            if proc.poll() is not None and frames.empty():
                raise RuntimeError(
                    f"worker exited ({proc.returncode}) before sending a complete frame"
                )
            continue
        if not line:
            continue
        frame = json.loads(line)
        if frame.get("type") == "output":
            continue
        reply = respond(frame)
        if reply is not None:
            proc.stdin.write((json.dumps(reply) + "\n").encode())
            proc.stdin.flush()
            continue
        if frame.get("type") == "complete":
            return frame


def run(
    pike: pathlib.Path,
    *,
    trace_path: pathlib.Path | None,
    seccomp_enabled: bool,
    timeout: float,
) -> tuple[dict, str]:
    cmd = [str(pike), "--internal-codemode-worker"]
    if trace_path is not None:
        strace = shutil.which("strace")
        if strace is None:
            raise FileNotFoundError("strace")
        cmd = [strace, "-f", "-qq", "-o", str(trace_path), "-e", "trace=all", "--", *cmd]
    env = dict(os.environ)
    if seccomp_enabled:
        env.pop("PIKE_CODEMODE_SECCOMP", None)
    else:
        env["PIKE_CODEMODE_SECCOMP"] = "off"
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        env=env,
    )
    try:
        complete = drive(proc, timeout)
    finally:
        try:
            proc.stdin.close()  # type: ignore[union-attr]
        except Exception:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    trace = trace_path.read_text(encoding="utf-8", errors="replace") if trace_path else ""
    return complete, trace


def default_pike() -> pathlib.Path | None:
    candidates = [
        ROOT / "build" / "release" / "pike",
        ROOT / "build" / "dev" / "pike",
        ROOT / "build" / "relwithdebinfo" / "pike",
    ]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    return None


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pike", type=pathlib.Path, help="Pike binary to audit")
    parser.add_argument("--skip-trace", action="store_true",
                        help="Only run the functional (filter-enabled) pass")
    parser.add_argument("--keep-trace", action="store_true",
                        help="Keep the strace artifact and print its path")
    parser.add_argument("--json", action="store_true", help="Emit a JSON report")
    parser.add_argument("--timeout", type=float, default=60.0)
    args = parser.parse_args(argv)

    pike = args.pike or default_pike()
    if pike is None or not pike.exists():
        print("error: no pike binary found; pass --pike build/release/pike", file=sys.stderr)
        return 2

    report: dict = {"pike": str(pike)}
    failures: list[str] = []

    complete, _ = run(pike, trace_path=None, seccomp_enabled=True, timeout=args.timeout)
    report["functional"] = {
        "script_stop": complete.get("script_stop"),
        "error": complete.get("error_message"),
    }
    if complete.get("script_stop") != "completed":
        failures.append(
            "worker failed under the seccomp filter: "
            f"{complete.get('script_stop')} {complete.get('error_message') or ''}".strip()
        )

    if not args.skip_trace:
        if shutil.which("strace") is None:
            report["trace"] = {"skipped": "strace not installed"}
        else:
            with tempfile.TemporaryDirectory(prefix="pike-syscall-audit-") as tmp:
                trace_path = pathlib.Path(tmp) / "worker.trace"
                trace_complete, trace = run(
                    pike, trace_path=trace_path, seccomp_enabled=False,
                    timeout=args.timeout)
                allowed = parse_allowlist(WORKER_SOURCE.read_text(encoding="utf-8"))
                observed = parse_trace(trace, after_filter=True)
                used = set().union(*observed.values()) if observed else set()
                missing = sorted(used - allowed)
                unused = sorted(allowed - used)
                report["trace"] = {
                    "script_stop": trace_complete.get("script_stop"),
                    "error": trace_complete.get("error_message"),
                    "allowlist": sorted(allowed),
                    "observed": sorted(used),
                    "missing": missing,
                    "unused": unused,
                    "pids": {str(pid): sorted(calls) for pid, calls in observed.items()},
                }
                if args.keep_trace:
                    kept = ROOT / "build" / "bench" / "worker_syscalls.trace"
                    kept.parent.mkdir(parents=True, exist_ok=True)
                    kept.write_text(trace, encoding="utf-8")
                    report["trace"]["artifact"] = str(kept)
                if trace_complete.get("script_stop") != "completed":
                    failures.append(
                        "worker failed during trace pass: "
                        f"{trace_complete.get('script_stop')} "
                        f"{trace_complete.get('error_message') or ''}".strip()
                    )
                if not used:
                    failures.append("trace pass observed zero syscalls after filter boundary")
                if missing:
                    failures.append(
                        "syscalls issued after the filter but not allowed: "
                        + ", ".join(missing)
                    )

    report["ok"] = not failures
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(f"binary: {pike}")
        fn = report["functional"]
        print(f"functional (filter on): {fn['script_stop']}"
              + (f" ({fn['error']})" if fn["error"] else ""))
        trace = report.get("trace", {})
        if "skipped" in trace:
            print(f"trace: skipped ({trace['skipped']})")
        elif trace:
            print(f"observed after filter: {len(trace['observed'])} syscalls")
            print(f"allowlist: {len(trace['allowlist'])} syscalls")
            if trace["unused"]:
                print(f"allowed but unused: {', '.join(trace['unused'])}")
            if trace["missing"]:
                print(f"MISSING from allowlist: {', '.join(trace['missing'])}")
            if trace.get("artifact"):
                print(f"trace artifact: {trace['artifact']}")
        for failure in failures:
            print(f"FAIL: {failure}")
        print("OK" if not failures else "FAILED")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
