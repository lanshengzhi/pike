#!/usr/bin/env python3
"""Offline Codemode Multi-Tool Aggregation Benchmark Harness.

Generates a deterministic, self-contained multi-package repository fixture
under a fresh `/tmp/pike-bench-codemode-*` directory (zero dependency on git
state or user home files) and drives Pike's `codemode` tool via `--mode host`
with `--tools +codemode` against a local loopback Anthropic SSE server.

Measures exact tool execution latency (`tool_started` to `tool_completed`) and
full Host Protocol turn latency for multi-tool aggregation workloads (`find`,
`grep`, `read`, `edit`, `bash`), plus a head-to-head comparison of 1-turn
`codemode` aggregation vs 10-turn direct serial tool calls.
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
    from .bench_search import (
        NUM_PACKAGES,
        build_anthropic_tool_use_sse,
        generate_fixture_repo,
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
except ImportError:  # Direct execution: python3 scripts/bench/bench_codemode.py
    from bench_daemon import (
        LoopbackAnthropicServer,
        aggregate_mode_runs,
        build_anthropic_text_sse,
        make_clean_env,
        write_provider_config,
    )
    from bench_search import (
        NUM_PACKAGES,
        build_anthropic_tool_use_sse,
        generate_fixture_repo,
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
OUT_DIR = REPO_ROOT / "build" / "bench" / "codemode"
TMP_ROOT: Path | None = None

EDIT_TARGET_COUNT = 4
DIRECT_READ_COUNT = 8


def _js_find_grep_read_join() -> str:
    return """
const foundRaw = await tools.find({ pattern: "*.hpp" });
const allHeaders = foundRaw.split(/\\r?\\n/).map(s => s.trim()).filter(Boolean);
const grepRaw = await tools.grep({ pattern: "kHeaderSentinelToken", glob: "*.hpp", literal: true });
const sentinelPaths = Array.from(new Set(
  grepRaw.split(/\\r?\\n/)
    .map(l => l.trim())
    .filter(l => l.includes(":"))
    .map(l => l.split(":")[0])
)).sort();
const docs = await Promise.all(
  sentinelPaths.map(p => tools.read({ path: p, structured: true }))
);
const totalLines = docs.reduce((acc, d) => acc + (d.total_lines || (d.lines ? d.lines.length : 0)), 0);
return {
  total_headers: allHeaders.length,
  sentinel_headers: sentinelPaths.length,
  total_lines: totalLines,
  first_path: sentinelPaths[0] || "",
  last_path: sentinelPaths[sentinelPaths.length - 1] || "",
};
""".strip()


def _js_concurrent_read_fanout() -> str:
    return """
const foundRaw = await tools.find({ pattern: "packages/*/src/mod_00.cpp" });
const paths = foundRaw.split(/\\r?\\n/).map(s => s.trim()).filter(Boolean).sort();
const docs = await Promise.all(
  paths.map(p => tools.read({ path: p, structured: true }))
);
let totalLines = 0;
let needleFiles = 0;
const ranked = [];
for (let i = 0; i < docs.length; ++i) {
  const lines = docs[i].lines || [];
  const lineCount = docs[i].total_lines || lines.length;
  totalLines += lineCount;
  if (lines.some(l => l.includes("PIKE_SEARCH_NEEDLE_LITERAL"))) {
    needleFiles += 1;
  }
  ranked.push({ path: paths[i], lines: lineCount });
}
ranked.sort((a, b) => (b.lines - a.lines) || a.path.localeCompare(b.path));
return {
  file_count: paths.length,
  needle_files: needleFiles,
  total_lines: totalLines,
  top3: ranked.slice(0, 3),
};
""".strip()


def _js_search_edit_verify() -> str:
    return """
const grepBefore = await tools.grep({
  pattern: "Deterministic benchmark fixture module 0[0-3]",
  literal: false,
});
const paths = Array.from(new Set(
  grepBefore.split(/\\r?\\n/)
    .map(l => l.trim())
    .filter(l => l.includes(":"))
    .map(l => l.split(":")[0])
)).sort();
for (const p of paths) {
  const doc = await tools.read({ path: p, structured: true });
  const targetLine = (doc.lines || []).find(l => l.startsWith("Deterministic benchmark fixture module"));
  if (!targetLine) throw new Error("missing target line in " + p);
  await tools.edit({
    path: p,
    edits: [{ old_text: targetLine, new_text: targetLine + "\\nCODEMODE_BATCH_VERIFIED" }],
  });
}
const sh = await tools.bash({
  command: "grep -l CODEMODE_BATCH_VERIFIED packages/pkg_0[0-3]/README.md | wc -l",
});
const grepAfter = await tools.grep({ pattern: "CODEMODE_BATCH_VERIFIED", literal: true });
const verifiedPaths = Array.from(new Set(
  grepAfter.split(/\\r?\\n/)
    .map(l => l.trim())
    .filter(l => l.includes(":"))
    .map(l => l.split(":")[0])
)).sort();
return {
  matched_before: paths.length,
  edited: paths.length,
  bash_exit: sh.exit_code,
  bash_count: parseInt(String(sh.output || "").trim(), 10),
  verified_after: verifiedPaths.length,
};
""".strip()


def _js_mixed_error_recovery() -> str:
    return """
const tsRaw = await tools.find({ pattern: "packages/pkg_00/web/*.ts" });
const tsFiles = tsRaw.split(/\\r?\\n/).map(s => s.trim()).filter(Boolean).sort();
let missingCaught = false;
try {
  await tools.read({ path: "packages/pkg_00/web/does_not_exist.ts", structured: true });
} catch (_err) {
  missingCaught = true;
}
const validDoc = await tools.read({ path: tsFiles[0], structured: true });
const sh = await tools.bash({ command: "printf 'warn-payload\\n'; exit 7" });
return {
  found_ts: tsFiles.length,
  missing_caught: missingCaught,
  valid_lines: validDoc.total_lines || (validDoc.lines ? validDoc.lines.length : 0),
  bash_exit: sh.exit_code,
  bash_has_warn: String(sh.output || "").includes("warn-payload"),
};
""".strip()


def _js_aggregation_vs_direct() -> str:
    return """
const foundRaw = await tools.find({ pattern: "packages/pkg_0[0-7]/include/mod_00.hpp" });
const paths = foundRaw.split(/\\r?\\n/).map(s => s.trim()).filter(Boolean).sort();
const grepRaw = await tools.grep({ pattern: "kHeaderSentinelToken", glob: "*.hpp", literal: true });
const grepHits = grepRaw.split(/\\r?\\n/).filter(l => l.includes("kHeaderSentinelToken")).length;
const docs = await Promise.all(
  paths.map(p => tools.read({ path: p, structured: true }))
);
const totalLines = docs.reduce((acc, d) => acc + (d.total_lines || (d.lines ? d.lines.length : 0)), 0);
return {
  found_count: paths.length,
  grep_hits: grepHits,
  total_lines: totalLines,
};
""".strip()


CODEMODE_CASES: dict[str, dict[str, Any]] = {
    "cm1_find_grep_read_join": {
        "code": _js_find_grep_read_join(),
        "nested_tools": ["find", "grep", "read"],
        "reset_readmes": False,
    },
    "cm2_concurrent_read_fanout": {
        "code": _js_concurrent_read_fanout(),
        "nested_tools": ["find", "read"],
        "reset_readmes": False,
    },
    "cm3_search_edit_verify": {
        "code": _js_search_edit_verify(),
        "nested_tools": ["grep", "read", "edit", "bash"],
        "reset_readmes": True,
    },
    "cm4_mixed_error_recovery": {
        "code": _js_mixed_error_recovery(),
        "nested_tools": ["find", "read", "bash"],
        "reset_readmes": False,
    },
}


def parse_codemode_json(content_text: str) -> dict[str, Any] | None:
    """Extract the JSON object returned by a codemode script from tool result text."""
    text = content_text.strip()
    if not text:
        return None
    try:
        parsed = json.loads(text)
        if isinstance(parsed, dict):
            return parsed
    except json.JSONDecodeError:
        pass
    first = text.find("{")
    last = text.rfind("}")
    if first != -1 and last > first:
        try:
            parsed = json.loads(text[first : last + 1])
            if isinstance(parsed, dict):
                return parsed
        except json.JSONDecodeError:
            return None
    return None


def verify_codemode_output(case_name: str, content_text: str, *, is_error: bool) -> bool:
    """Verify codemode execution succeeded, had no ignored leaks, and matched ground truth."""
    if is_error or not content_text:
        return False
    if "build/" in content_text or "node_modules/" in content_text:
        return False
    data = parse_codemode_json(content_text)
    if not isinstance(data, dict):
        return False

    if case_name == "cm1_find_grep_read_join":
        return (
            data.get("total_headers") == NUM_PACKAGES * 8
            and data.get("sentinel_headers") == 16
            and isinstance(data.get("total_lines"), int)
            and data["total_lines"] >= 16 * 8
            and data.get("first_path") == "packages/pkg_00/include/mod_00.hpp"
            and data.get("last_path") == "packages/pkg_15/include/mod_00.hpp"
        )
    if case_name == "cm2_concurrent_read_fanout":
        top3 = data.get("top3")
        return (
            data.get("file_count") == NUM_PACKAGES
            and data.get("needle_files") == 12
            and isinstance(data.get("total_lines"), int)
            and data["total_lines"] >= NUM_PACKAGES * 100
            and isinstance(top3, list)
            and len(top3) == 3
        )
    if case_name == "cm3_search_edit_verify":
        return (
            data.get("matched_before") == EDIT_TARGET_COUNT
            and data.get("edited") == EDIT_TARGET_COUNT
            and data.get("bash_exit") == 0
            and data.get("bash_count") == EDIT_TARGET_COUNT
            and data.get("verified_after") == EDIT_TARGET_COUNT
        )
    if case_name == "cm4_mixed_error_recovery":
        return (
            data.get("found_ts") == 4
            and data.get("missing_caught") is True
            and isinstance(data.get("valid_lines"), int)
            and data["valid_lines"] >= 4
            and data.get("bash_exit") == 7
            and data.get("bash_has_warn") is True
        )
    if case_name == "cm5_codemode_single_turn":
        return (
            data.get("found_count") == DIRECT_READ_COUNT
            and data.get("grep_hits") == 16
            and isinstance(data.get("total_lines"), int)
            and data["total_lines"] >= DIRECT_READ_COUNT * 8
        )
    return False


def reset_edit_targets(fixture_repo: Path) -> None:
    """Restore the 4 README.md files modified by cm3_search_edit_verify."""
    for p in range(EDIT_TARGET_COUNT):
        readme = fixture_repo / "packages" / f"pkg_{p:02d}" / "README.md"
        readme.write_text(
            f"# Package pkg_{p:02d}\n\nDeterministic benchmark fixture module {p:02d}.\n",
            encoding="utf-8",
        )


def _extract_tool_result_text(ev: dict[str, Any]) -> str:
    result = ev.get("result") or {}
    blocks = result.get("content") or []
    parts: list[str] = []
    for blk in blocks:
        if isinstance(blk, dict) and isinstance(blk.get("text"), str):
            parts.append(blk["text"])
    return "\n".join(parts)


def _count_tool_results(req_obj: dict[str, Any]) -> int:
    msgs = req_obj.get("messages")
    if not isinstance(msgs, list):
        return 0
    total = 0
    for msg in msgs:
        if not isinstance(msg, dict) or msg.get("role") != "user":
            continue
        content = msg.get("content")
        if isinstance(content, list):
            for blk in content:
                if isinstance(blk, dict) and blk.get("type") == "tool_result":
                    total += 1
    return total


class HostCodemodeSession:
    """Persistent `--mode host` Pike session with `+codemode` enabled."""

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
            "--tools", "+codemode",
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
        self._send(make_init_request("pike", "init", history_projection="metadata_only"))
        ok_resp, _ = self._read_until(
            lambda o: o.get("type") == "response" and o.get("id") == "init" and o.get("success") is True
        )
        ok_snap, _ = (self._read_until(is_host_snapshot_event) if ok_resp else (False, 0.0))
        if not ok_snap:
            raise RuntimeError("pike host (+codemode) failed to become ready")

    def _send(self, obj: dict[str, Any]) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def _read_until(self, predicate, timeout_s: float = 30.0) -> tuple[bool, float]:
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
            raise RuntimeError("new_session failed during codemode benchmark")

    def run_turn(self, label: str, *, expected_tool_calls: int, verifier) -> dict[str, Any]:
        self._seq += 1
        req_id = f"p-{self._seq}"
        t_start = time.perf_counter()
        active_start: float | None = None
        total_tool_exec_s = 0.0
        tool_calls = 0
        tool_errors = 0
        last_tool_name: str | None = None
        last_tool_text = ""
        last_tool_is_error = True
        llm_turns = 0

        def on_event(ev: dict[str, Any]) -> bool:
            nonlocal active_start, total_tool_exec_s, tool_calls, tool_errors
            nonlocal last_tool_name, last_tool_text, last_tool_is_error, llm_turns
            patch = host_patch(ev)
            if patch is not None:
                pkind = patch.get("kind")
                if pkind == "record_appended":
                    rec = patch.get("record") or {}
                    if rec.get("type") == "assistant":
                        llm_turns += 1
                elif pkind == "tool_started":
                    active_start = time.perf_counter()
                    tool = patch.get("tool") or {}
                    last_tool_name = tool.get("tool_name")
                    tool_calls += 1
                elif pkind == "tool_completed":
                    if active_start is not None:
                        total_tool_exec_s += time.perf_counter() - active_start
                        active_start = None
                    rec = patch.get("record") or {}
                    last_tool_is_error = not bool(rec.get("success", False))
                    if last_tool_is_error:
                        tool_errors += 1
                    last_tool_text = str(rec.get("content", "") or "")
                elif pkind == "run_finished":
                    return True
                return False
            if is_run_settled_event(ev):
                return True
            return False

        self._send(make_prompt_request("pike", req_id, f"run {label}"))
        settled, t_settled = self._read_until(on_event)

        tool_exec_ms = round(total_tool_exec_s * 1000.0, 2) if tool_calls > 0 else None
        turn_e2e_ms = round((t_settled - t_start) * 1000.0, 2) if settled else None
        output_ok = (
            settled
            and tool_calls == expected_tool_calls
            and tool_errors == 0
            and tool_exec_ms is not None
            and verifier(last_tool_name, last_tool_text, last_tool_is_error)
        )
        return {
            "ok": output_ok,
            "tool_calls": tool_calls,
            "llm_turns": llm_turns,
            "tool_exec_ms": tool_exec_ms,
            "turn_e2e_ms": turn_e2e_ms,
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


def build_direct_serial_steps() -> list[tuple[str, dict[str, Any]]]:
    """Build the 10-step direct RPC tool sequence equivalent to cm5_codemode_single_turn."""
    steps: list[tuple[str, dict[str, Any]]] = [
        ("find", {"pattern": "packages/pkg_0[0-7]/include/mod_00.hpp"}),
        ("grep", {"pattern": "kHeaderSentinelToken", "glob": "*.hpp", "literal": True}),
    ]
    for p in range(DIRECT_READ_COUNT):
        steps.append(("read", {"path": f"packages/pkg_{p:02d}/include/mod_00.hpp"}))
    return steps


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "codemode")
    parser.add_argument("--repeats", type=int, default=5, help="Measured iterations per case (default: 5)")
    parser.add_argument("--warmup", type=int, default=1, help="Warmup iterations per case (default: 1)")
    args = parser.parse_args(argv)
    if args.repeats < 1 or args.warmup < 0:
        parser.error("--repeats must be >= 1 and --warmup must be >= 0")
    return args


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-codemode-")
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    isolate_home(TMP_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    agent_dir = TMP_ROOT / "pike-agent"
    fixture_repo = TMP_ROOT / "fixture_repo"
    fixture_meta = generate_fixture_repo(fixture_repo)
    env = make_clean_env(agent_dir)

    active_plan: dict[str, Any] = {"steps": [], "seq": 0}
    done_sse = build_anthropic_text_sse("done")

    def responder(req_obj: dict[str, Any]) -> bytes:
        done_steps = _count_tool_results(req_obj)
        steps: list[tuple[str, dict[str, Any]]] = active_plan["steps"]
        if done_steps >= len(steps):
            return done_sse
        tool_name, tool_args = steps[done_steps]
        active_plan["seq"] += 1
        return build_anthropic_tool_use_sse(f"tu_{active_plan['seq']}", tool_name, tool_args)

    server = LoopbackAnthropicServer(responder=responder)
    write_provider_config(agent_dir, server.base_url)

    summary: dict[str, Any] = {
        "fixture": fixture_meta,
        "cases": {},
        "comparison": {},
        "cleanup_verified": False,
    }
    session: RpcCodemodeSession | None = None

    try:
        session = HostCodemodeSession(agent_dir, fixture_repo, env)

        # CM1-CM4: multi-tool aggregation workloads inside codemode
        for case_name, spec in CODEMODE_CASES.items():
            active_plan["steps"] = [("codemode", {"code": spec["code"]})]

            def _make_verifier(name: str):
                return lambda tname, text, is_err: (
                    tname == "codemode" and verify_codemode_output(name, text, is_error=is_err)
                )

            verifier = _make_verifier(case_name)
            for _ in range(args.warmup):
                if spec["reset_readmes"]:
                    reset_edit_targets(fixture_repo)
                session.reset_session()
                session.run_turn(case_name, expected_tool_calls=1, verifier=verifier)

            runs: list[dict[str, Any]] = []
            for _ in range(args.repeats):
                if spec["reset_readmes"]:
                    reset_edit_targets(fixture_repo)
                session.reset_session()
                runs.append(session.run_turn(case_name, expected_tool_calls=1, verifier=verifier))

            agg = aggregate_mode_runs(runs, ("tool_exec_ms", "turn_e2e_ms"))
            agg["nested_tools"] = spec["nested_tools"]
            summary["cases"][case_name] = agg
            print(
                f"[codemode/{case_name}] median={agg['median']} "
                f"(nested={spec['nested_tools']}, ok={agg['all_ok']})",
                flush=True,
            )

        # CM5: 1-turn codemode aggregation vs 10-turn direct serial tool calls
        cm5_code_steps = [("codemode", {"code": _js_aggregation_vs_direct()})]
        cm5_direct_steps = build_direct_serial_steps()

        def verify_cm5_code(tname, text, is_err) -> bool:
            return tname == "codemode" and verify_codemode_output(
                "cm5_codemode_single_turn", text, is_error=is_err
            )

        def verify_cm5_direct(tname, text, is_err) -> bool:
            return tname == "read" and not is_err and "kHeaderSentinelToken" in text

        for arm_name, steps, verifier in (
            ("cm5_codemode_single_turn", cm5_code_steps, verify_cm5_code),
            ("cm5_direct_serial_10_turns", cm5_direct_steps, verify_cm5_direct),
        ):
            active_plan["steps"] = steps
            for _ in range(args.warmup):
                session.reset_session()
                session.run_turn(arm_name, expected_tool_calls=len(steps), verifier=verifier)

            runs = []
            for _ in range(args.repeats):
                session.reset_session()
                runs.append(session.run_turn(arm_name, expected_tool_calls=len(steps), verifier=verifier))

            agg = aggregate_mode_runs(runs, ("tool_exec_ms", "turn_e2e_ms", "tool_calls", "llm_turns"))
            summary["comparison"][arm_name] = agg
            print(
                f"[codemode/{arm_name}] median={agg['median']} (ok={agg['all_ok']})",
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
        f"[codemode] Saved {summary_path} | cleanup_verified={summary['cleanup_verified']}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
