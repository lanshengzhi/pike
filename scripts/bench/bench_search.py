#!/usr/bin/env python3
"""Offline Native `grep` and `find` Tool Latency Benchmark Harness.

Generates a deterministic, self-contained multi-package repository fixture
under a fresh `/tmp/pike-bench-search-*` directory (zero dependency on git
state or user home files) and drives Pike's native `grep` and `find` tools via
`--mode host` against a local loopback Anthropic SSE server.

Measures exact native tool execution latency (`tool_started` to
`tool_completed`) and full Host Protocol turn latency for 7 representative
search workloads, verifying correctness and `.gitignore` pruning on every run.
"""

from __future__ import annotations

import argparse
import json
import os
import select
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

try:
    from .bench_daemon import (
        LoopbackAnthropicServer,
        aggregate_mode_runs,
        build_anthropic_text_sse,
        make_clean_env,
        write_provider_config,
    )
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import (
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_init_request,
        make_new_session_request,
        make_prompt_request,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_search.py
    from bench_daemon import (
        LoopbackAnthropicServer,
        aggregate_mode_runs,
        build_anthropic_text_sse,
        make_clean_env,
        write_provider_config,
    )
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import (
        host_patch,
        is_host_snapshot_event,
        is_run_settled_event,
        make_init_request,
        make_new_session_request,
        make_prompt_request,
    )

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PI_BIN = shutil.which("pi") or "pi"
PIKE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "search"
TMP_ROOT: Path | None = None

NUM_PACKAGES = 24
HEADERS_PER_PKG = 8
SOURCES_PER_PKG = 12
TS_PER_PKG = 4
IGNORED_BUILD_FILES = 120
IGNORED_NODE_MODS = 60

SEARCH_CASES: dict[str, dict[str, Any]] = {
    "grep_literal": {
        "tool": "grep",
        "args": {"pattern": "PIKE_SEARCH_NEEDLE_LITERAL", "literal": True},
        "min_lines": 20,
        "must_contain": "PIKE_SEARCH_NEEDLE_LITERAL",
    },
    "grep_regex": {
        "tool": "grep",
        "args": {"pattern": r"dispatch_handler_[0-9]{2}_(alpha|beta)", "literal": False},
        "min_lines": 16,
        "must_contain": "dispatch_handler_",
    },
    "grep_glob_filtered": {
        "tool": "grep",
        "args": {"pattern": "kHeaderSentinelToken", "glob": "*.hpp", "literal": True},
        "min_lines": 14,
        "must_contain": ".hpp:",
    },
    "grep_limit_100": {
        "tool": "grep",
        "args": {"pattern": "kDefaultBufferSize", "literal": True, "limit": 100},
        "min_lines": 100,
        "must_contain": "limit reached",
    },
    "find_ext": {
        "tool": "find",
        "args": {"pattern": "*.hpp"},
        "min_lines": NUM_PACKAGES * HEADERS_PER_PKG,
        "must_contain": ".hpp",
    },
    "find_nested_glob": {
        "tool": "find",
        "args": {"pattern": "packages/pkg_0*/**/*.cpp"},
        "min_lines": 10 * SOURCES_PER_PKG,
        "must_contain": "packages/pkg_00/",
    },
    "find_all": {
        "tool": "find",
        "args": {"pattern": "**/*", "limit": 1000},
        "min_lines": NUM_PACKAGES * (HEADERS_PER_PKG + SOURCES_PER_PKG + TS_PER_PKG + 1),
        "must_contain": "packages/pkg_23/",
    },
}


def build_anthropic_tool_use_sse(tool_id: str, tool_name: str, tool_args: dict[str, Any]) -> bytes:
    """Build deterministic Anthropic Messages SSE frames invoking one tool."""
    args_json = json.dumps(tool_args, separators=(",", ":"))
    events = [
        ("message_start", {"type": "message_start", "message": {"usage": {"input_tokens": 17}}}),
        (
            "content_block_start",
            {
                "type": "content_block_start",
                "index": 0,
                "content_block": {"type": "tool_use", "id": tool_id, "name": tool_name},
            },
        ),
        (
            "content_block_delta",
            {
                "type": "content_block_delta",
                "index": 0,
                "delta": {"type": "input_json_delta", "partial_json": args_json},
            },
        ),
        ("content_block_stop", {"type": "content_block_stop", "index": 0}),
        (
            "message_delta",
            {"type": "message_delta", "delta": {"stop_reason": "tool_use"}, "usage": {"output_tokens": 12}},
        ),
        ("message_stop", {"type": "message_stop"}),
    ]
    parts = [f"event: {ev}\ndata: {json.dumps(data, separators=(',', ':'))}\n\n" for ev, data in events]
    return "".join(parts).encode("utf-8")


def generate_fixture_repo(root: Path) -> dict[str, int]:
    """Create a deterministic multi-package repository fixture with `.gitignore` decoys."""
    root.mkdir(parents=True, exist_ok=True)
    (root / ".gitignore").write_text("build/\nnode_modules/\n*.o\n*.bin\n", encoding="utf-8")

    filler_lines = [
        f"  total += compute_slot_metric(ctx, {i:03d}, kStrideFactor);"
        for i in range(96)
    ]
    filler_block = "\n".join(filler_lines)

    tracked_files = 0
    total_bytes = 0

    for p in range(NUM_PACKAGES):
        pkg_dir = root / "packages" / f"pkg_{p:02d}"
        inc_dir = pkg_dir / "include"
        src_dir = pkg_dir / "src"
        web_dir = pkg_dir / "web"
        inc_dir.mkdir(parents=True, exist_ok=True)
        src_dir.mkdir(parents=True, exist_ok=True)
        web_dir.mkdir(parents=True, exist_ok=True)

        for h in range(HEADERS_PER_PKG):
            sentinel = "inline constexpr int kHeaderSentinelToken = 42;\n" if (p < 16 and h == 0) else ""
            text = (
                f"#pragma once\n"
                f"namespace pkg_{p:02d} {{\n"
                f"{sentinel}"
                f"struct Module{h:02d}State {{\n"
                f"  int id{{{p * 100 + h}}};\n"
                f"  int version{{1}};\n"
                f"}};\n"
                f"int evaluate_mod_{h:02d}(const Module{h:02d}State& s);\n"
                f"}}  // namespace pkg_{p:02d}\n"
            )
            data = text.encode("utf-8")
            (inc_dir / f"mod_{h:02d}.hpp").write_bytes(data)
            tracked_files += 1
            total_bytes += len(data)

        for s in range(SOURCES_PER_PKG):
            needle_a = "// marker: PIKE_SEARCH_NEEDLE_LITERAL primary\n" if (p < 12 and s == 0) else ""
            needle_b = "// marker: PIKE_SEARCH_NEEDLE_LITERAL secondary\n" if (p < 12 and s == 0) else ""
            kind = "alpha" if (p % 2 == 0) else "beta"
            regex_line = f"int dispatch_handler_{p:02d}_{kind}(int x) {{ return x + {p}; }}\n" if (p < 18 and s == 1) else ""
            text = (
                f"#include \"mod_{s % HEADERS_PER_PKG:02d}.hpp\"\n"
                f"namespace pkg_{p:02d} {{\n"
                f"constexpr int kDefaultBufferSize = {4096 + s * 64};\n"
                f"{needle_a}"
                f"{regex_line}"
                f"int run_unit_{s:02d}(int ctx) {{\n"
                f"  int total = kDefaultBufferSize;\n"
                f"{filler_block}\n"
                f"{needle_b}"
                f"  return total;\n"
                f"}}\n"
                f"}}  // namespace pkg_{p:02d}\n"
            )
            data = text.encode("utf-8")
            (src_dir / f"mod_{s:02d}.cpp").write_bytes(data)
            tracked_files += 1
            total_bytes += len(data)

        for w in range(TS_PER_PKG):
            text = (
                f"export interface Comp{w:02d}Props {{ id: number; label: string; }}\n"
                f"export function renderComp{w:02d}(props: Comp{w:02d}Props): string {{\n"
                f"  return `pkg_{p:02d}/comp_{w:02d}:${{props.id}}:${{props.label}}`;\n"
                f"}}\n"
            )
            data = text.encode("utf-8")
            (web_dir / f"comp_{w:02d}.ts").write_bytes(data)
            tracked_files += 1
            total_bytes += len(data)

        readme = f"# Package pkg_{p:02d}\n\nDeterministic benchmark fixture module {p:02d}.\n".encode("utf-8")
        (pkg_dir / "README.md").write_bytes(readme)
        tracked_files += 1
        total_bytes += len(readme)

    # Ignored decoy trees that must be pruned by `.gitignore`
    ignored_files = 0
    build_dir = root / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    for i in range(IGNORED_BUILD_FILES):
        decoy = (
            f"// PIKE_SEARCH_NEEDLE_LITERAL\n"
            f"// dispatch_handler_99_alpha\n"
            f"constexpr int kHeaderSentinelToken = {i};\n"
            f"constexpr int kDefaultBufferSize = {i};\n"
        ).encode("utf-8")
        (build_dir / f"gen_{i:03d}.cpp").write_bytes(decoy)
        ignored_files += 1

    nm_root = root / "node_modules"
    for i in range(IGNORED_NODE_MODS):
        dep_dir = nm_root / f"dep_{i:02d}"
        dep_dir.mkdir(parents=True, exist_ok=True)
        decoy = (
            f"// PIKE_SEARCH_NEEDLE_LITERAL\n"
            f"// dispatch_handler_99_beta\n"
            f"export const kDefaultBufferSize = {i};\n"
        ).encode("utf-8")
        (dep_dir / "index.js").write_bytes(decoy)
        ignored_files += 1

    return {
        "packages": NUM_PACKAGES,
        "tracked_files": tracked_files,
        "ignored_files": ignored_files,
        "tracked_bytes": total_bytes,
    }


def verify_tool_output(case: dict[str, Any], content_text: str, *, is_error: bool) -> bool:
    """Verify native tool succeeded, met expected match count, and respected `.gitignore`."""
    if is_error or not content_text:
        return False
    if "build/" in content_text or "node_modules/" in content_text:
        return False
    must = case.get("must_contain")
    if must and must not in content_text:
        return False
    lines = [ln for ln in content_text.splitlines() if ln.strip()]
    return len(lines) >= int(case["min_lines"])


def _extract_tool_result_text(ev: dict[str, Any]) -> str:
    result = ev.get("result") or {}
    blocks = result.get("content") or []
    parts: list[str] = []
    for blk in blocks:
        if isinstance(blk, dict) and isinstance(blk.get("text"), str):
            parts.append(blk["text"])
    return "\n".join(parts)


def _request_has_tool_result(req_obj: dict[str, Any]) -> bool:
    msgs = req_obj.get("messages")
    if not isinstance(msgs, list) or not msgs:
        return False
    last = msgs[-1]
    if not isinstance(last, dict) or last.get("role") != "user":
        return False
    content = last.get("content")
    if isinstance(content, list):
        return any(isinstance(b, dict) and b.get("type") == "tool_result" for b in content)
    return False


class HostSearchSession:
    """Persistent `--mode host` Pike session driving native `grep`/`find` tool turns."""

    def __init__(self, agent_dir: Path, fixture_repo: Path, env: dict[str, str]):
        cmd = [
            PIKE_BIN,
            "--agent-dir", str(agent_dir),
            "--no-daemon",
            "--no-session",
            "--offline",
            "--no-mcp",
            "--no-context-files",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            "--tools", "grep,find",
            "--mode", "host",
        ]
        self.proc = subprocess.Popen(
            cmd,
            cwd=str(fixture_repo),
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self._fd = self.proc.stdout.fileno()
        self._buf = bytearray()
        self._seq = 0
        # Wait for Host Protocol handshake + initial snapshot
        self._send(make_init_request("pike", "init", history_projection="metadata_only"))
        ok_resp, _ = self._read_until(
            lambda o: o.get("type") == "response" and o.get("id") == "init" and o.get("success") is True
        )
        ok_snap, _ = (self._read_until(is_host_snapshot_event) if ok_resp else (False, 0.0))
        if not ok_snap:
            raise RuntimeError("pike host failed to become ready")

    def _send(self, obj: dict[str, Any]) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def _read_until(self, predicate, timeout_s: float = 20.0) -> tuple[bool, float]:
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            while b"\n" in self._buf:
                nl = self._buf.index(b"\n")
                raw = bytes(self._buf[:nl]).strip()
                del self._buf[: nl + 1]
                if not raw:
                    continue
                try:
                    obj = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    continue
                if predicate(obj):
                    return True, time.perf_counter()
            remaining = max(0.0, deadline - time.perf_counter())
            ready, _, _ = select.select([self._fd], [], [], min(0.1, remaining))
            if not ready:
                continue
            chunk = os.read(self._fd, 65536)
            if not chunk:
                return False, time.perf_counter()
            self._buf.extend(chunk)
        return False, time.perf_counter()

    def reset_session(self) -> None:
        self._seq += 1
        req_id = f"ns-{self._seq}"
        self._send(make_new_session_request("pike", req_id))
        ok, _ = self._read_until(
            lambda o: o.get("type") == "response" and o.get("id") == req_id and o.get("success") is True
        )
        if not ok:
            raise RuntimeError("new_session failed during search benchmark")

    def run_case_once(self, case_name: str, case: dict[str, Any]) -> dict[str, Any]:
        self._seq += 1
        req_id = f"p-{self._seq}"
        t_start = time.perf_counter()
        t_tool_start: float | None = None
        t_tool_end: float | None = None
        tool_name_seen: str | None = None
        tool_is_error = True
        tool_text = ""

        def on_event(ev: dict[str, Any]) -> bool:
            nonlocal t_tool_start, t_tool_end, tool_name_seen, tool_is_error, tool_text
            patch = host_patch(ev)
            if patch is not None:
                pkind = patch.get("kind")
                if pkind == "tool_started":
                    t_tool_start = time.perf_counter()
                    tool = patch.get("tool") or {}
                    tool_name_seen = tool.get("tool_name")
                elif pkind == "tool_completed":
                    t_tool_end = time.perf_counter()
                    rec = patch.get("record") or {}
                    tool_is_error = not bool(rec.get("success", False))
                    tool_text = str(rec.get("content", "") or "")
                elif pkind == "run_finished":
                    return True
                return False
            if is_run_settled_event(ev):
                return True
            return False

        self._send(make_prompt_request("pike", req_id, f"run {case_name}"))
        settled, t_settled = self._read_until(on_event)

        tool_exec_ms = (
            round((t_tool_end - t_tool_start) * 1000.0, 2)
            if (t_tool_start is not None and t_tool_end is not None)
            else None
        )
        turn_e2e_ms = round((t_settled - t_start) * 1000.0, 2) if settled else None
        output_ok = (
            settled
            and tool_name_seen == case["tool"]
            and tool_exec_ms is not None
            and verify_tool_output(case, tool_text, is_error=tool_is_error)
        )
        return {
            "ok": output_ok,
            "tool": case["tool"],
            "tool_exec_ms": tool_exec_ms,
            "turn_e2e_ms": turn_e2e_ms,
            "result_lines": len(tool_text.splitlines()) if tool_text else 0,
        }

    def close(self) -> int:
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
        except OSError:
            pass
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        try:
            return self.proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return self.proc.wait(timeout=2.0)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "search")
    parser.add_argument("--repeats", type=int, default=7, help="Measured iterations per case (default: 7)")
    parser.add_argument("--warmup", type=int, default=2, help="Warmup iterations per case (default: 2)")
    args = parser.parse_args(argv)
    if args.repeats < 1 or args.warmup < 0:
        parser.error("--repeats must be >= 1 and --warmup must be >= 0")
    return args


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-search-")
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    agent_dir = TMP_ROOT / "pike-agent"
    fixture_repo = TMP_ROOT / "fixture_repo"
    fixture_meta = generate_fixture_repo(fixture_repo)
    env = make_clean_env(agent_dir)

    active_case: dict[str, Any] = {"name": "", "spec": None, "seq": 0}
    done_sse = build_anthropic_text_sse("done")

    def responder(req_obj: dict[str, Any]) -> bytes:
        if _request_has_tool_result(req_obj):
            return done_sse
        spec = active_case["spec"]
        active_case["seq"] += 1
        return build_anthropic_tool_use_sse(f"tu_{active_case['seq']}", spec["tool"], spec["args"])

    server = LoopbackAnthropicServer(responder=responder)
    write_provider_config(agent_dir, server.base_url)

    summary: dict[str, Any] = {
        "fixture": fixture_meta,
        "cases": {},
        "cleanup_verified": False,
    }
    session: RpcSearchSession | None = None

    try:
        session = HostSearchSession(agent_dir, fixture_repo, env)
        for case_name, spec in SEARCH_CASES.items():
            active_case["name"] = case_name
            active_case["spec"] = spec

            for _ in range(args.warmup):
                session.reset_session()
                session.run_case_once(case_name, spec)

            runs: list[dict[str, Any]] = []
            for _ in range(args.repeats):
                session.reset_session()
                runs.append(session.run_case_once(case_name, spec))

            agg = aggregate_mode_runs(runs, ("tool_exec_ms", "turn_e2e_ms"))
            summary["cases"][case_name] = agg
            print(
                f"[search/{case_name}] median={agg['median']} "
                f"(lines={runs[0]['result_lines']}, ok={agg['all_ok']})",
                flush=True,
            )
    finally:
        if session is not None:
            session.close()
        server.close()
        shutil.rmtree(TMP_ROOT, ignore_errors=True)
        summary["cleanup_verified"] = not TMP_ROOT.exists()

    summary_path = OUT_DIR / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(
        f"[search] Saved {summary_path} | cleanup_verified={summary['cleanup_verified']}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
