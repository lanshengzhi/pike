#!/usr/bin/env python3
"""Harbor / Terminal-Bench Pluggable Agent Adapter for Pi (symmetric to PikeHarborAgent).

Usage with Harbor (`https://github.com/laude-institute/harbor`):
    harbor run \
      --dataset terminal-bench@2.0 \
      --agent-import-path scripts.bench.harbor_pi_agent:PiHarborAgent \
      --model kimi-coding/kimi-for-coding

To align Pi's 4-tool default (`read,bash,edit,write`) with Pike's 6-tool default
(`+grep,+find`), set `PI_HARBOR_TOOLS=+grep,+find` (or pass `--tools +grep,+find`
in local smoke mode).

Also executable directly for local/containerized single-task smoke checks:
    python3 scripts/bench/harbor_pi_agent.py \
      --pi-repo /home/lansy/Work/github/coding-agent/pi \
      --tools +grep,+find \
      --provider kimi-coding --model kimi-for-coding \
      --cwd /path/to/repo --prompt "Fix failing unit test"
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import subprocess
import time
from pathlib import Path
from typing import Any

try:
    from .common import PI_FLAVORS, default_pi_bin, default_pi_repo, resolve_pi_target
    from .pike_protocol import compute_effective_cost_usd, parse_agent_events
except ImportError:
    from common import PI_FLAVORS, default_pi_bin, default_pi_repo, resolve_pi_target
    from pike_protocol import compute_effective_cost_usd, parse_agent_events


def build_pi_harbor_command(
    *,
    pi_bin: str,
    provider: str,
    model: str,
    thinking: str,
    prompt: str,
    tools: str | None = None,
    extra_args: list[str] | None = None,
) -> list[str]:
    """Build a deterministic non-interactive Pi invocation symmetric to PikeHarborAgent."""
    cmd = [
        pi_bin,
        "--no-session",
        "--no-context-files",
        "--no-extensions",
        "--no-mcp",
        "--no-skills",
        "--no-prompt-templates",
        "--no-themes",
        "--mode", "json",
        "--provider", provider,
        "--model", model,
        "--thinking", thinking,
    ]
    if tools:
        cmd.extend(["--tools", tools])
    if extra_args:
        cmd.extend(extra_args)
    cmd.extend(["-p", prompt])
    return cmd


def parse_pi_json_trajectory(
    raw_ndjson: str,
    *,
    provider: str = "",
    model: str = "",
) -> dict[str, Any]:
    """Parse Pi `--mode json` NDJSON into Harbor-compatible metrics matching PikeHarborAgent."""
    events: list[tuple[float, dict[str, Any]]] = []
    for idx, line in enumerate(raw_ndjson.splitlines()):
        s = line.strip()
        if not s:
            continue
        try:
            obj = json.loads(s)
        except json.JSONDecodeError:
            continue
        events.append((float(idx) * 0.001, obj))
    parsed = parse_agent_events(events, detailed=True)
    tok = parsed.get("tokens") or {}
    return {
        "turns": parsed.get("turns", 0),
        "total_tool_calls": parsed.get("total_tool_calls", 0),
        "tool_calls_by_name": parsed.get("tool_calls_by_name", {}),
        "tool_errors": parsed.get("tool_errors", 0),
        "n_input_tokens": int(tok.get("input", 0) or 0),
        "n_output_tokens": int(tok.get("output", 0) or 0),
        "n_cache_tokens": int(tok.get("cache_read", 0) or 0),
        "cache_hit_pct": tok.get("cache_hit_pct", 0.0),
        "effective_cost_usd": compute_effective_cost_usd(tok, provider=provider, model=model),
        "stop_reason": parsed.get("stop_reason"),
        "final_text": parsed.get("final_text", ""),
    }


def _split_model_name(model_name: str | None) -> tuple[str, str]:
    if not model_name:
        return (
            os.environ.get("PIKE_BENCH_PROVIDER", "kimi-coding"),
            os.environ.get("PIKE_BENCH_MODEL", "kimi-for-coding"),
        )
    if "/" in model_name:
        prov, mid = model_name.split("/", 1)
        return prov, mid
    return os.environ.get("PIKE_BENCH_PROVIDER", "kimi-coding"), model_name


try:
    from harbor.agents.installed.base import BaseInstalledAgent, ExecInput  # type: ignore
    from harbor.models.agent.context import AgentContext  # type: ignore

    _HARBOR_AVAILABLE = True
except ImportError:
    _HARBOR_AVAILABLE = False
    BaseInstalledAgent = object  # type: ignore[misc, assignment]
    ExecInput = dict  # type: ignore[misc, assignment]
    AgentContext = Any  # type: ignore[misc, assignment]


class PiHarborAgent(BaseInstalledAgent):  # type: ignore[misc]
    """Harbor-compatible agent adapter for Pi coding-agent."""

    @staticmethod
    def name() -> str:
        return "pi"

    def version(self) -> str:
        return os.environ.get("PI_HARBOR_VERSION", "1.10.0")

    def create_run_agent_commands(self, instruction: str) -> list[Any]:
        provider, model = _split_model_name(getattr(self, "model_name", None))
        thinking = os.environ.get("PIKE_BENCH_THINKING", "high")
        pi_bin = os.environ.get("PI_CONTAINER_BIN", "/usr/local/bin/pi")
        tools = os.environ.get("PI_HARBOR_TOOLS") or None
        cmd = build_pi_harbor_command(
            pi_bin=pi_bin,
            provider=provider,
            model=model,
            thinking=thinking,
            prompt=instruction,
            tools=tools,
        )
        shell_cmd = f"{shlex.join(cmd)} > /logs/agent/pi_events.jsonl 2> /logs/agent/pi_stderr.log"
        if _HARBOR_AVAILABLE:
            return [ExecInput(command=shell_cmd)]
        return [{"command": shell_cmd}]

    def populate_context_post_run(self, context: Any) -> None:
        logs_dir = getattr(self, "logs_dir", None)
        if not logs_dir:
            return
        log_path = Path(logs_dir) / "pi_events.jsonl"
        if not log_path.is_file():
            return
        provider, model = _split_model_name(getattr(self, "model_name", None))
        metrics = parse_pi_json_trajectory(
            log_path.read_text(encoding="utf-8", errors="replace"),
            provider=provider,
            model=model,
        )
        for attr in ("n_input_tokens", "n_output_tokens", "n_cache_tokens"):
            if hasattr(context, attr):
                setattr(context, attr, metrics[attr])
        if hasattr(context, "cost_usd") and metrics["effective_cost_usd"] is not None:
            context.cost_usd = metrics["effective_cost_usd"]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pi-bin", default=default_pi_bin())
    parser.add_argument("--pi-repo", default=default_pi_repo())
    parser.add_argument("--pi-flavor", choices=PI_FLAVORS, default=os.environ.get("PI_FLAVOR", "auto"))
    parser.add_argument("--tools", default=os.environ.get("PI_HARBOR_TOOLS"),
                        help="Optional Pi --tools override (e.g. '+grep,+find' to match Pike 6-tool default)")
    parser.add_argument("--provider", default=os.environ.get("PIKE_BENCH_PROVIDER", "kimi-coding"))
    parser.add_argument("--model", default=os.environ.get("PIKE_BENCH_MODEL", "kimi-for-coding"))
    parser.add_argument("--thinking", default=os.environ.get("PIKE_BENCH_THINKING", "high"))
    parser.add_argument("--cwd", default=".")
    parser.add_argument("--prompt", required=True)
    args = parser.parse_args(argv)

    pi_bin, _ = resolve_pi_target(args.pi_bin, pi_repo=args.pi_repo, pi_flavor=args.pi_flavor)
    cmd = build_pi_harbor_command(
        pi_bin=pi_bin,
        provider=args.provider,
        model=args.model,
        thinking=args.thinking,
        prompt=args.prompt,
        tools=args.tools,
    )
    t0 = time.perf_counter()
    res = subprocess.run(cmd, cwd=args.cwd, capture_output=True, text=True)
    wall_s = round(time.perf_counter() - t0, 2)
    metrics = parse_pi_json_trajectory(res.stdout, provider=args.provider, model=args.model)
    print(json.dumps({"rc": res.returncode, "wall_s": wall_s, **metrics}, indent=2, ensure_ascii=False))
    return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
