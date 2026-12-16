"""Shared Pike Host Protocol (v1) / Pi RPC helpers and JSONL v3->v4 conversion."""

from __future__ import annotations

import json
import math
import os
import re
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

HOST_PROTOCOL_VERSION = 1

_PIKE_MESSAGE_RECORD_TYPES = frozenset({
    "user",
    "assistant",
    "tool_result",
    "bash_execution",
    "custom_message",
    "compaction",
    "branch_summary",
    "context_handoff",
})

_PI_TO_PIKE_STOP_REASON = {
    "stop": "stop",
    "endTurn": "stop",
    "end_turn": "stop",
    "toolUse": "tool_calls",
    "tool_use": "tool_calls",
    "tool_calls": "tool_calls",
    "length": "length",
    "maxTokens": "length",
    "max_tokens": "length",
    "aborted": "aborted",
    "error": "error",
}


def is_pike_profile(profile: str) -> bool:
    return profile == "pike" or profile.startswith("pike_")


def interactive_headless_mode(profile: str) -> str:
    """Return the interactive headless CLI mode for a profile (`host` for Pike, `rpc` for Pi)."""
    return "host" if is_pike_profile(profile) else "rpc"


def normalize_cli_mode(profile: str, mode: str) -> str:
    """Map legacy `rpc` mode to `host` for Pike while preserving Pi's `rpc` mode."""
    if is_pike_profile(profile) and mode == "rpc":
        return "host"
    return mode


def make_init_request(
    profile: str,
    req_id: str,
    *,
    history_projection: str = "full",
) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {
            "type": "request",
            "id": req_id,
            "command": "initialize",
            "params": {
                "protocol_version": HOST_PROTOCOL_VERSION,
                "history_projection": history_projection,
            },
        }
    return {"id": req_id, "type": "get_state"}


def make_get_history_request(profile: str, req_id: str) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {"type": "request", "id": req_id, "command": "get_history", "params": {}}
    return {"id": req_id, "type": "get_messages"}


def make_new_session_request(profile: str, req_id: str) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {"type": "request", "id": req_id, "command": "new_session", "params": {}}
    return {"id": req_id, "type": "new_session"}


def make_prompt_request(profile: str, req_id: str, prompt: str) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {
            "type": "request",
            "id": req_id,
            "command": "submit_prompt",
            "params": {"prompt": prompt},
        }
    return {"id": req_id, "type": "prompt", "message": prompt}


def make_user_bash_request(profile: str, req_id: str, command: str) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {
            "type": "request",
            "id": req_id,
            "command": "run_user_bash",
            "params": {"command": command},
        }
    return {"id": req_id, "type": "bash", "command": command}


def make_abort_user_bash_request(profile: str, req_id: str) -> dict[str, Any]:
    if is_pike_profile(profile):
        return {"type": "request", "id": req_id, "command": "abort_user_bash", "params": {}}
    return {"id": req_id, "type": "abort_bash"}


def is_response_for(obj: dict[str, Any], req_id: str, *, require_success: bool = False) -> bool:
    if obj.get("type") != "response" or obj.get("id") != req_id:
        return False
    return (obj.get("success") is True) if require_success else True


def is_host_snapshot_event(obj: dict[str, Any]) -> bool:
    return obj.get("type") == "event" and obj.get("event") == "snapshot" and isinstance(obj.get("snapshot"), dict)


def host_patch(obj: dict[str, Any]) -> dict[str, Any] | None:
    if obj.get("type") == "event" and obj.get("event") == "patch":
        patch = obj.get("patch")
        if isinstance(patch, dict):
            return patch
    return None


def is_run_settled_event(obj: dict[str, Any]) -> bool:
    """True for Pi `agent_settled` or Pike Host Protocol `run_finished` patch."""
    if obj.get("type") == "agent_settled":
        return True
    patch = host_patch(obj)
    return patch is not None and patch.get("kind") == "run_finished"


def is_user_bash_output_event(obj: dict[str, Any]) -> str | None:
    """Return output delta text for Pi `bash_execution_update` or Pike `user_bash_output_delta`."""
    if obj.get("type") == "bash_execution_update":
        delta = obj.get("delta")
        return delta if isinstance(delta, str) else ""
    patch = host_patch(obj)
    if patch is not None and patch.get("kind") == "user_bash_output_delta":
        text = patch.get("text")
        return text if isinstance(text, str) else ""
    return None


def extract_pike_history_messages(snapshot: dict[str, Any]) -> tuple[int, dict[str, int]]:
    """Count message-bearing records and role breakdown from a Pike ReadModel snapshot."""
    records = snapshot.get("records")
    if not isinstance(records, list):
        return 0, {}
    counts: dict[str, int] = {}
    total = 0
    for rec in records:
        if not isinstance(rec, dict):
            continue
        rtype = str(rec.get("type", ""))
        if rtype not in _PIKE_MESSAGE_RECORD_TYPES:
            continue
        total += 1
        counts[rtype] = counts.get(rtype, 0) + 1
    return total, dict(sorted(counts.items()))


def _try_parse_json_object(raw: Any) -> Any:
    if isinstance(raw, (dict, list)):
        return raw
    if isinstance(raw, str) and raw.strip():
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return raw
    return raw


def _extract_pi_tool_result_text(evt: dict[str, Any]) -> str:
    res = evt.get("result")
    if isinstance(res, dict):
        content = res.get("content")
        if isinstance(content, list):
            parts: list[str] = []
            for item in content:
                if isinstance(item, dict) and item.get("type") == "text":
                    parts.append(str(item.get("text", "")))
            return "".join(parts)
        if isinstance(content, str):
            return content
    return ""


def _extract_pike_assistant_text(rec: dict[str, Any]) -> str:
    text = rec.get("text")
    if isinstance(text, str) and text.strip():
        return text
    blocks = rec.get("blocks")
    if isinstance(blocks, list):
        joined = "".join(
            str(b.get("text", ""))
            for b in blocks
            if isinstance(b, dict) and b.get("type") == "text"
        )
        if joined.strip():
            return joined
    return ""


def _record_usage(
    usage: dict[str, Any],
    per_turn_usage: list[dict[str, Any]],
    totals: dict[str, Any],
) -> None:
    inp = int(usage.get("input", 0) or 0)
    outp = int(usage.get("output", 0) or 0)
    cr = int(usage.get("cacheRead", usage.get("cache_read", 0)) or 0)
    cw = int(usage.get("cacheWrite", usage.get("cache_write", 0)) or 0)
    reas = int(usage.get("reasoning", 0) or 0)
    tot = int(usage.get("totalTokens", usage.get("total_tokens", 0)) or (inp + outp + cr + cw))
    cost_obj = usage.get("cost") or {}
    cost = float(cost_obj.get("total", 0.0) or 0.0) if isinstance(cost_obj, dict) else 0.0

    totals["input"] += inp
    totals["output"] += outp
    totals["cache_read"] += cr
    totals["cache_write"] += cw
    totals["reasoning"] += reas
    totals["total"] += tot
    totals["cost"] += cost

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


def parse_agent_events(
    events: list[tuple[float, dict[str, Any]]],
    *,
    detailed: bool = False,
) -> dict[str, Any]:
    """Parse either Pi JSONL/RPC events or Pike Host Protocol (`snapshot`/`patch`) events."""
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

    totals: dict[str, Any] = {
        "input": 0,
        "output": 0,
        "cache_read": 0,
        "cache_write": 0,
        "reasoning": 0,
        "total": 0,
        "cost": 0.0,
    }
    per_turn_usage: list[dict[str, Any]] = []
    stop_reason: str | None = None
    last_assistant_text = ""
    thinking_chars = 0
    text_chars = 0

    for rel_s, evt in events:
        etype = evt.get("type")

        # --- Pike Host Protocol (`--mode json` / `--mode host`) ---
        patch = host_patch(evt)
        if patch is not None:
            kind = patch.get("kind")
            if kind == "prompt_admitted":
                if agent_start_s is None:
                    agent_start_s = rel_s
            elif kind == "assistant_text_delta":
                delta = str(patch.get("text", ""))
                if first_token_s is None:
                    first_token_s = rel_s
                if delta and first_text_s is None:
                    first_text_s = rel_s
                text_chars += len(delta)
            elif kind == "assistant_reasoning_delta":
                delta = str(patch.get("text", ""))
                if first_token_s is None:
                    first_token_s = rel_s
                if delta and first_thinking_s is None:
                    first_thinking_s = rel_s
                thinking_chars += len(delta)
            elif kind == "assistant_tool_call_delta":
                if first_token_s is None:
                    first_token_s = rel_s
            elif kind == "tool_started":
                tool = patch.get("tool") or {}
                tname = tool.get("tool_name") or "unknown"
                tid = tool.get("tool_call_id") or f"{tname}-{len(active_tools)}"
                args_obj = _try_parse_json_object(tool.get("arguments_json"))
                tool_calls[tname] = tool_calls.get(tname, 0) + 1
                active_tools[tid] = {
                    "id": tid,
                    "name": tname,
                    "start_s": rel_s,
                    "args": args_obj,
                    "nested": False,
                }
            elif kind == "tool_completed":
                rec = patch.get("record") or {}
                tid = patch.get("tool_call_id") or rec.get("tool_call_id") or ""
                tname = rec.get("tool_name") or "unknown"
                dur_ms = None
                args_obj = _try_parse_json_object(rec.get("arguments_json"))
                if tid in active_tools:
                    info = active_tools.pop(tid)
                    tname = info["name"]
                    if args_obj is None:
                        args_obj = info["args"]
                    dur_ms = round((rel_s - info["start_s"]) * 1000.0, 2)
                    tool_durations_ms.append(dur_ms)
                is_err = not bool(rec.get("success", False))
                if is_err:
                    tool_errors += 1
                    tool_errors_by_name[tname] = tool_errors_by_name.get(tname, 0) + 1
                res_text = str(rec.get("content", "") or "")
                res_details = _try_parse_json_object(rec.get("details_json"))
                if tname == "codemode" and isinstance(res_details, dict):
                    calls = res_details.get("calls")
                    if isinstance(calls, list):
                        for c in calls:
                            if not isinstance(c, dict):
                                continue
                            cname = str(c.get("name") or "unknown")
                            nested_tool_calls[cname] = nested_tool_calls.get(cname, 0) + 1
                    failed_cnt = int(res_details.get("nested_calls_failed", 0) or 0)
                    cancelled_cnt = int(res_details.get("nested_calls_cancelled", 0) or 0)
                    nested_tool_errors += failed_cnt + cancelled_cnt
                if detailed:
                    record: dict[str, Any] = {
                        "toolCallId": tid,
                        "name": tname,
                        "nested": False,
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
            elif kind == "record_appended":
                rec = patch.get("record") or {}
                if rec.get("type") == "assistant":
                    turns += 1
                    usage = rec.get("usage")
                    if isinstance(usage, dict) and usage:
                        _record_usage(usage, per_turn_usage, totals)
                    if rec.get("stop_reason"):
                        stop_reason = str(rec["stop_reason"])
                    txt = _extract_pike_assistant_text(rec)
                    if txt:
                        last_assistant_text = txt
            elif kind == "run_finished":
                if patch.get("finish_reason") and not stop_reason:
                    stop_reason = str(patch["finish_reason"])
            continue

        # --- Pi JSONL / RPC events ---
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
            if detailed:
                res_text = _extract_pi_tool_result_text(evt)
                res_details = (evt.get("result") or {}).get("details") if isinstance(evt.get("result"), dict) else None
                record = {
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
            if isinstance(usage, dict) and usage:
                _record_usage(usage, per_turn_usage, totals)
            if msg.get("stopReason"):
                stop_reason = msg.get("stopReason")
            content = msg.get("content")
            if isinstance(content, list):
                txt = "".join(
                    b.get("text", "")
                    for b in content
                    if isinstance(b, dict) and b.get("type") == "text"
                )
                if txt.strip():
                    last_assistant_text = txt
            elif isinstance(content, str) and content.strip():
                last_assistant_text = content

    total_prompt_tokens = totals["input"] + totals["cache_read"]
    cache_hit_pct = round((totals["cache_read"] / total_prompt_tokens) * 100, 1) if total_prompt_tokens > 0 else 0.0
    t01_hit_pct = per_turn_usage[0]["cache_hit_pct"] if per_turn_usage else 0.0
    in_session_collapses = sum(
        1 for i, u in enumerate(per_turn_usage)
        if i >= 1 and u["cacheRead"] == 0 and u["input"] > 0
    )
    steady_turns = per_turn_usage[1:]
    steady_cr = sum(u["cacheRead"] for u in steady_turns)
    steady_inp = sum(u["input"] for u in steady_turns)
    steady_hit_pct = round((steady_cr / (steady_cr + steady_inp)) * 100, 1) if (steady_cr + steady_inp) > 0 else 0.0

    tokens: dict[str, Any] = {
        "input": totals["input"],
        "output": totals["output"],
        "cache_read": totals["cache_read"],
        "cache_write": totals["cache_write"],
        "reasoning": totals["reasoning"],
        "total": totals["total"],
        "cache_hit_pct": cache_hit_pct,
        "steady_cache_hit_pct": steady_hit_pct,
        "t01_cache_hit_pct": t01_hit_pct,
        "in_session_cache_collapses": in_session_collapses,
    }

    result: dict[str, Any] = {
        "agent_start_ms": round(agent_start_s * 1000, 1) if agent_start_s is not None else None,
        "ttft_ms": round(first_token_s * 1000, 1) if first_token_s is not None else None,
        "first_thinking_ms": round(first_thinking_s * 1000, 1) if first_thinking_s is not None else None,
        "first_text_ms": round(first_text_s * 1000, 1) if first_text_s is not None else None,
        "turns": turns,
        "total_tool_calls": sum(tool_calls.values()),
        "tool_calls_by_name": tool_calls,
        "tool_errors": tool_errors,
        "tool_exec_total_ms": round(sum(tool_durations_ms), 2 if detailed else 1),
        "tokens": tokens,
        "reported_cost_usd": round(totals["cost"], 6),
        "per_turn_usage": per_turn_usage,
        "stop_reason": stop_reason,
        "thinking_chars": thinking_chars,
        "text_chars": text_chars,
        "final_text": last_assistant_text,
    }
    if detailed:
        result["tool_errors_by_name"] = tool_errors_by_name
        result["nested_tool_calls_by_name"] = nested_tool_calls
        result["nested_tool_errors"] = nested_tool_errors
        result["tool_records"] = tool_records
    return result


# ---------------------------------------------------------------------------
# JSONL v3 (Pi) -> JSONL v4 (Pike snake_case) conversion
# ---------------------------------------------------------------------------
def _flatten_content_text(content: Any) -> str:
    if isinstance(content, str):
        return content
    if isinstance(content, list):
        parts: list[str] = []
        for blk in content:
            if isinstance(blk, dict) and blk.get("type") == "text":
                parts.append(str(blk.get("text", "")))
        return "".join(parts)
    return ""


def _convert_usage_v3_to_v4(usage: Any) -> dict[str, Any]:
    if not isinstance(usage, dict):
        return {}
    out: dict[str, Any] = {
        "input": int(usage.get("input", 0) or 0),
        "output": int(usage.get("output", 0) or 0),
        "cache_read": int(usage.get("cacheRead", usage.get("cache_read", 0)) or 0),
        "cache_write": int(usage.get("cacheWrite", usage.get("cache_write", 0)) or 0),
        "total_tokens": int(usage.get("totalTokens", usage.get("total_tokens", 0)) or 0),
    }
    if usage.get("reasoning"):
        out["reasoning"] = int(usage["reasoning"])
    cost = usage.get("cost")
    if isinstance(cost, dict):
        out["cost"] = {
            "input": float(cost.get("input", 0.0) or 0.0),
            "output": float(cost.get("output", 0.0) or 0.0),
            "cache_read": float(cost.get("cacheRead", cost.get("cache_read", 0.0)) or 0.0),
            "cache_write": float(cost.get("cacheWrite", cost.get("cache_write", 0.0)) or 0.0),
            "total": float(cost.get("total", 0.0) or 0.0),
        }
    return out


def convert_pi_v3_record_to_pike_v4(rec: dict[str, Any]) -> dict[str, Any]:
    """Convert one Pi JSONL v3 entry object to a valid Pike JSONL v4 snake_case entry."""
    rtype = rec.get("type")
    if rtype == "session":
        out: dict[str, Any] = {
            "type": "session",
            "version": 4,
            "id": str(rec.get("id") or "00000000-0000-4000-8000-000000000000"),
            "timestamp": str(rec.get("timestamp") or "2024-01-01T00:00:00.000Z"),
            "cwd": str(rec.get("cwd") or "/"),
        }
        parent_session = rec.get("parentSession") or rec.get("parent_session")
        if parent_session:
            out["parent_session"] = str(parent_session)
        return out

    base = {
        "id": str(rec.get("id") or ""),
        "parent_id": rec.get("parentId", rec.get("parent_id")),
        "timestamp": str(rec.get("timestamp") or "2024-01-01T00:00:00.000Z"),
    }

    if rtype == "message":
        msg = rec.get("message") if isinstance(rec.get("message"), dict) else {}
        role = msg.get("role")
        ts_ms = int(msg.get("timestamp", 0) or 0)
        if role == "user":
            return {
                "type": "user",
                **base,
                "text": _flatten_content_text(msg.get("content")),
                "template_name": "",
                "timestamp_ms": ts_ms,
            }
        if role == "assistant":
            text_parts: list[str] = []
            reasoning_parts: list[str] = []
            tool_calls: list[dict[str, Any]] = []
            blocks: list[dict[str, Any]] = []
            content = msg.get("content")
            if isinstance(content, list):
                for blk in content:
                    if not isinstance(blk, dict):
                        continue
                    btype = blk.get("type")
                    if btype == "text":
                        t = str(blk.get("text", ""))
                        text_parts.append(t)
                        blocks.append({"type": "text", "text": t})
                    elif btype == "thinking":
                        th = str(blk.get("thinking", ""))
                        reasoning_parts.append(th)
                        blocks.append({"type": "thinking", "thinking": th})
                    elif btype in ("toolCall", "tool_use"):
                        args = blk.get("arguments", blk.get("input", {}))
                        args_json = args if isinstance(args, str) else json.dumps(args, separators=(",", ":"), ensure_ascii=False)
                        cid = str(blk.get("id") or "")
                        cname = str(blk.get("name") or "")
                        tool_calls.append({"id": cid, "name": cname, "arguments": args_json})
                        blocks.append({"type": "tool_use", "id": cid, "name": cname, "input_json": args_json})
            elif isinstance(content, str):
                text_parts.append(content)
                blocks.append({"type": "text", "text": content})
            raw_stop = str(msg.get("stopReason") or msg.get("stop_reason") or "stop")
            out = {
                "type": "assistant",
                **base,
                "usage": _convert_usage_v3_to_v4(msg.get("usage")),
                "stop_reason": _PI_TO_PIKE_STOP_REASON.get(raw_stop, "stop"),
                "timestamp_ms": ts_ms,
            }
            if text_parts:
                out["text"] = "".join(text_parts)
            if reasoning_parts:
                out["reasoning"] = "".join(reasoning_parts)
            if tool_calls:
                out["tool_calls"] = tool_calls
            if msg.get("provider"):
                out["provider"] = str(msg["provider"])
            if msg.get("model"):
                out["model"] = str(msg["model"])
            if msg.get("errorMessage"):
                out["error_message"] = str(msg["errorMessage"])
            if blocks:
                out["blocks"] = blocks
            return out
        if role == "toolResult":
            text = _flatten_content_text(msg.get("content"))
            return {
                "type": "tool_result",
                **base,
                "tool_call_id": str(msg.get("toolCallId") or ""),
                "tool_name": str(msg.get("toolName") or "unknown"),
                "success": not bool(msg.get("isError", False)),
                "content": text,
                "raw_byte_size": len(text.encode("utf-8")),
                "timestamp_ms": ts_ms,
            }
        if role == "bashExecution":
            exit_code = int(msg.get("exitCode", 0) or 0)
            cancelled = bool(msg.get("cancelled", False))
            return {
                "type": "bash_execution",
                **base,
                "command": str(msg.get("command") or ""),
                "output": str(msg.get("output") or ""),
                "exit_code": exit_code,
                "success": (exit_code == 0 and not cancelled),
                "cancelled": cancelled,
                "truncated": bool(msg.get("truncated", False)),
                "exclude_from_context": bool(msg.get("excludeFromContext", False)),
                "timestamp_ms": ts_ms,
            }
        return {
            "type": "custom_message",
            **base,
            "custom_type": str(msg.get("customType") or role or "custom"),
            "text": _flatten_content_text(msg.get("content")) or str(msg.get("summary") or ""),
            "display": bool(msg.get("display", True)),
            "timestamp_ms": ts_ms,
        }

    if rtype == "model_change":
        return {
            "type": "model_change",
            **base,
            "provider": str(rec.get("provider") or ""),
            "model_id": str(rec.get("modelId") or rec.get("model_id") or ""),
        }
    if rtype == "thinking_level_change":
        return {
            "type": "thinking_level_change",
            **base,
            "thinking_level": str(rec.get("thinkingLevel") or rec.get("thinking_level") or "off"),
        }
    if rtype == "compaction":
        return {
            "type": "compaction",
            **base,
            "summary": str(rec.get("summary") or ""),
            "compacted_record_count": int(rec.get("compactedRecordCount", 0) or 0),
            "first_kept_record_id": str(rec.get("firstKeptEntryId") or rec.get("first_kept_record_id") or ""),
            "kept_record_count": int(rec.get("keptRecordCount", 0) or 0),
            "tokens_before": int(rec.get("tokensBefore", rec.get("tokens_before", 0)) or 0),
        }
    if rtype == "branch_summary":
        return {
            "type": "branch_summary",
            **base,
            "summary": str(rec.get("summary") or ""),
            "source_record_id": str(rec.get("fromId") or rec.get("source_record_id") or ""),
        }
    if rtype == "label":
        return {
            "type": "label",
            **base,
            "target_id": str(rec.get("targetId") or rec.get("target_id") or ""),
            "label": str(rec.get("label") or ""),
        }
    if rtype == "session_info":
        return {
            "type": "session_info",
            **base,
            "name": str(rec.get("name") or ""),
        }
    if rtype == "custom_message":
        return {
            "type": "custom_message",
            **base,
            "custom_type": str(rec.get("customType") or rec.get("custom_type") or "custom"),
            "text": _flatten_content_text(rec.get("content")) or str(rec.get("text") or ""),
            "display": bool(rec.get("display", True)),
            "timestamp_ms": int(rec.get("timestamp_ms", 0) or 0),
        }
    if rtype == "custom" and rec.get("customType") == "codemode-store":
        data = rec.get("data") if isinstance(rec.get("data"), dict) else {}
        writes: dict[str, str | None] = {}
        if isinstance(data.get("set"), dict):
            for k, v in data["set"].items():
                writes[str(k)] = json.dumps(v, separators=(",", ":"), ensure_ascii=False)
        if isinstance(data.get("delete"), list):
            for k in data["delete"]:
                writes[str(k)] = None
        return {"type": "codemode_store", **base, "writes": writes}

    # Unknown custom/extension record: preserve parent chain via non-displayed custom_message.
    return {
        "type": "custom_message",
        **base,
        "custom_type": str(rec.get("customType") or rtype or "unknown"),
        "text": "",
        "display": False,
        "timestamp_ms": 0,
    }


def is_pike_v4_session_file(path: Path) -> bool:
    """Inspect the first non-empty line to check whether a JSONL file is already Pike v4."""
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if not s:
                    continue
                obj = json.loads(s)
                return isinstance(obj, dict) and obj.get("type") == "session" and obj.get("version") == 4
    except (OSError, json.JSONDecodeError):
        return False
    return False


def convert_pi_v3_jsonl_to_pike_v4(src_path: Path, dst_path: Path) -> dict[str, Any]:
    """Stream-convert a Pi v3 JSONL session file to Pike v4 snake_case JSONL."""
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    if is_pike_v4_session_file(src_path):
        dst_path.write_bytes(src_path.read_bytes())
        return {"converted": False, "source_version": 4, "lines": sum(1 for _ in open(dst_path, "rb"))}

    lines_written = 0
    with (
        open(src_path, "r", encoding="utf-8", errors="replace") as fin,
        open(dst_path, "w", encoding="utf-8") as fout,
    ):
        for raw_line in fin:
            s = raw_line.strip()
            if not s:
                continue
            try:
                obj = json.loads(s)
            except json.JSONDecodeError:
                continue
            if not isinstance(obj, dict):
                continue
            converted = convert_pi_v3_record_to_pike_v4(obj)
            fout.write(json.dumps(converted, separators=(",", ":"), ensure_ascii=False) + "\n")
            lines_written += 1
    return {"converted": True, "source_version": 3, "lines": lines_written}


# ---------------------------------------------------------------------------
# Reliability (pass@k / pass^k), Effective Cost (Harness Tax), and Pi OAuth Bridge
# ---------------------------------------------------------------------------
# Cache-aware list pricing (USD per 1M tokens) used for Harness Tax normalization.
# Gateway-routed model IDs (e.g. provider="magpie", model="kimi-code-cn/kimi-for-coding")
# resolve via basename fallback against these canonical catalog entries.
MODEL_LIST_PRICING_PER_M: dict[str, dict[str, float]] = {
    "kimi-coding/kimi-for-coding": {"input": 0.95, "output": 4.0, "cache_read": 0.19, "cache_write": 0.0},
    "kimi-coding/kimi-for-coding-highspeed": {"input": 1.9, "output": 8.0, "cache_read": 0.38, "cache_write": 0.0},
    "kimi-coding/k3": {"input": 3.0, "output": 15.0, "cache_read": 0.3, "cache_write": 0.0},
    "kimi-coding/k3.1-pro": {"input": 3.0, "output": 15.0, "cache_read": 0.3, "cache_write": 0.0},
    "anthropic/claude-sonnet-4-5": {"input": 3.0, "output": 15.0, "cache_read": 0.3, "cache_write": 3.75},
    "anthropic/claude-opus-4-5": {"input": 5.0, "output": 25.0, "cache_read": 0.5, "cache_write": 6.25},
    "codex/gpt-6-luna": {"input": 0.10, "output": 0.50, "cache_read": 0.01, "cache_write": 0.125},
    "openai/gpt-5": {"input": 1.25, "output": 10.0, "cache_read": 0.125, "cache_write": 0.0},
    "openai/gpt-5-codex": {"input": 1.25, "output": 10.0, "cache_read": 0.125, "cache_write": 0.0},
}

_GATEWAY_MODELS_CACHE: dict[str, dict[str, dict[str, Any]]] = {}
_DEFAULT_MAGPIE_BASE_URL = "http://127.0.0.1:3425/v1"

_PI_OAUTH_PROVIDER_PROFILES: dict[str, dict[str, Any]] = {
    "kimi-coding": {
        "protocol": "anthropic_messages",
        "base_url": "https://api.kimi.com/coding",
        "compat": {"force_adaptive_thinking": True},
        "token_endpoint": "https://auth.kimi.com/api/oauth/token",
        "client_id": "17e5f671-d194-4dfb-9706-5516cb48c098",
        "models": [
            {
                "id": "kimi-for-coding",
                "name": "kimi-for-coding",
                "context_window": 1048576,
                "max_output_tokens": 32768,
                "input_modalities": ["text", "image"],
                "reasoning_levels": ["low", "medium", "high", "xhigh", "max"],
            },
            {
                "id": "kimi-for-coding-highspeed",
                "name": "Kimi For Coding HighSpeed",
                "context_window": 262144,
                "max_output_tokens": 32768,
                "input_modalities": ["text", "image"],
                "reasoning_levels": ["low", "medium", "high", "xhigh", "max"],
            },
            {
                "id": "k3",
                "name": "Kimi K3",
                "context_window": 1048576,
                "max_output_tokens": 131072,
                "input_modalities": ["text", "image"],
                "reasoning_levels": ["low", "medium", "high", "xhigh", "max"],
            },
        ],
    },
}


def compute_pass_at_k(n: int, c: int, k: int) -> float:
    """Unbiased pass@k estimator: probability >= 1 of k trials succeeds."""
    if n <= 0 or k <= 0:
        return 0.0
    k = min(k, n)
    if c <= 0:
        return 0.0
    if n - c < k:
        return 1.0
    return round(1.0 - (math.comb(n - c, k) / math.comb(n, k)), 4)


def compute_pass_pow_k(n: int, c: int, k: int) -> float:
    """Anthropic pass^k consistency metric: probability all k independent trials succeed."""
    if n <= 0 or k <= 0:
        return 0.0
    p = max(0.0, min(1.0, c / n))
    return round(p**k, 4)


def _clear_gateway_models_cache() -> None:
    """Clear the process-level /v1/models metadata cache (primarily for unit tests)."""
    _GATEWAY_MODELS_CACHE.clear()


def _normalize_models_endpoint(base_url: str) -> str:
    clean = base_url.strip().rstrip("/")
    if not clean:
        return ""
    if clean.endswith("/v1/models"):
        return clean
    if clean.endswith("/v1"):
        return f"{clean}/models"
    return f"{clean}/v1/models"


def _resolve_provider_base_url(provider: str, base_url: str | None = None) -> str | None:
    """Resolve a provider's gateway base URL from explicit arg, env, config.json, or magpie default."""
    if base_url and base_url.strip():
        return base_url.strip()
    env_url = os.environ.get("PIKE_BENCH_BASE_URL", "").strip()
    if env_url:
        return env_url
    prov = provider.strip()
    if prov:
        candidates: list[Path] = []
        agent_dir = os.environ.get("PIKE_AGENT_DIR", "").strip()
        if agent_dir:
            candidates.append(Path(agent_dir) / "config.json")
        xdg_cfg = os.environ.get("XDG_CONFIG_HOME", "").strip()
        if xdg_cfg:
            candidates.append(Path(xdg_cfg) / "pike" / "config.json")
        candidates.append(Path.home() / ".config" / "pike" / "config.json")
        for cfg_path in candidates:
            if not cfg_path.is_file():
                continue
            try:
                cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
                prov_obj = (cfg.get("providers") or {}).get(prov) if isinstance(cfg, dict) else None
                if isinstance(prov_obj, dict) and prov_obj.get("base_url"):
                    return str(prov_obj["base_url"]).strip()
            except (OSError, json.JSONDecodeError):
                continue
    if prov == "magpie":
        return _DEFAULT_MAGPIE_BASE_URL
    return None


def resolve_gateway_models_metadata(
    base_url: str | None,
    *,
    timeout_s: float = 1.5,
) -> dict[str, dict[str, Any]]:
    """Probe a gateway's `/v1/models` endpoint once per process, failing open silently when unreachable."""
    if not base_url or not base_url.strip():
        return {}
    endpoint = _normalize_models_endpoint(base_url)
    if not endpoint:
        return {}
    if endpoint in _GATEWAY_MODELS_CACHE:
        return _GATEWAY_MODELS_CACHE[endpoint]

    models_map: dict[str, dict[str, Any]] = {}
    try:
        req = urllib.request.Request(endpoint, headers={"Accept": "application/json"}, method="GET")
        with urllib.request.urlopen(req, timeout=timeout_s) as resp:
            payload = json.loads(resp.read().decode("utf-8", errors="replace"))
        entries = payload.get("data") if isinstance(payload, dict) else payload
        if isinstance(entries, list):
            for entry in entries:
                if isinstance(entry, dict) and entry.get("id"):
                    models_map[str(entry["id"])] = entry
    except (OSError, urllib.error.URLError, TimeoutError, ValueError, json.JSONDecodeError):
        models_map = {}

    _GATEWAY_MODELS_CACHE[endpoint] = models_map
    return models_map


def _match_gateway_model_entry(
    models_map: dict[str, dict[str, Any]],
    provider: str,
    model: str,
) -> dict[str, Any] | None:
    if not models_map or not model:
        return None
    prov_clean = provider.strip()
    model_clean = model.strip()
    for key in (model_clean, f"{prov_clean}/{model_clean}" if prov_clean else model_clean):
        if key in models_map:
            return models_map[key]
    basename = model_clean.rsplit("/", 1)[-1]
    if basename and basename in models_map:
        return models_map[basename]
    return None


def _parse_gateway_pricing_entry(entry: dict[str, Any]) -> dict[str, float] | None:
    """Convert gateway `/v1/models` pricing dict (per-token or per-1M USD) into per-1M USD rates."""
    pricing = entry.get("pricing")
    if not isinstance(pricing, dict):
        return None

    def _to_float(keys: tuple[str, ...], default: float | None = None) -> float | None:
        for k in keys:
            val = pricing.get(k)
            if val is None or val == "":
                continue
            try:
                return float(val)
            except (TypeError, ValueError):
                return None
        return default

    prompt = _to_float(("prompt", "input"))
    completion = _to_float(("completion", "output"))
    if prompt is None and completion is None:
        return None
    inp = float(prompt or 0.0)
    outp = float(completion or 0.0)
    cr = float(_to_float(("input_cache_read", "cache_read", "cacheRead"), 0.0) or 0.0)
    cw = float(_to_float(("input_cache_write", "cache_write", "cacheWrite"), 0.0) or 0.0)
    if inp < 0 or outp < 0 or cr < 0 or cw < 0:
        return None

    # Guard heuristic: per-token USD values (e.g. "0.0000001" == $0.10 / 1M) are < 0.01.
    scale = 1_000_000.0 if (inp < 0.01 and outp < 0.01) or (prompt is not None and inp < 0.01) else 1.0
    return {
        "input": round(inp * scale, 6),
        "output": round(outp * scale, 6),
        "cache_read": round(cr * scale, 6),
        "cache_write": round(cw * scale, 6),
    }


def _lookup_model_pricing(
    provider: str,
    model: str,
    *,
    base_url: str | None = None,
) -> dict[str, float] | None:
    """Resolve list pricing via explicit gateway `/v1/models`, static catalog, or inferred gateway probe."""
    provider_clean = provider.strip()
    model_clean = model.strip()
    if not model_clean:
        return None

    if base_url is not None:
        models_map = resolve_gateway_models_metadata(base_url)
        entry = _match_gateway_model_entry(models_map, provider_clean, model_clean)
        if entry is not None:
            parsed = _parse_gateway_pricing_entry(entry)
            if parsed is not None:
                return parsed

    for candidate in (f"{provider_clean}/{model_clean}" if provider_clean else model_clean, model_clean):
        if candidate in MODEL_LIST_PRICING_PER_M:
            return MODEL_LIST_PRICING_PER_M[candidate]
    basename = model_clean.rsplit("/", 1)[-1]
    if basename:
        for suffix in (f"/{model_clean}", f"/{basename}"):
            for catalog_key, pricing in MODEL_LIST_PRICING_PER_M.items():
                if catalog_key.endswith(suffix) or catalog_key == basename:
                    return pricing

    if base_url is None:
        inferred_url = _resolve_provider_base_url(provider_clean)
        if inferred_url:
            models_map = resolve_gateway_models_metadata(inferred_url)
            entry = _match_gateway_model_entry(models_map, provider_clean, model_clean)
            if entry is not None:
                parsed = _parse_gateway_pricing_entry(entry)
                if parsed is not None:
                    return parsed
    return None


def infer_default_protocol(
    provider: str,
    model: str,
    explicit_protocol: str | None = None,
    base_url: str | None = None,
) -> str | None:
    """Select wire protocol automatically when a model requires native OpenAI Responses."""
    if explicit_protocol is not None and str(explicit_protocol).strip():
        return str(explicit_protocol).strip()

    model_clean = model.strip()
    if not model_clean:
        return None

    eff_base_url = _resolve_provider_base_url(provider, base_url=base_url)
    if eff_base_url:
        models_map = resolve_gateway_models_metadata(eff_base_url)
        entry = _match_gateway_model_entry(models_map, provider, model_clean)
        if entry is not None:
            endpoints = entry.get("native_endpoints")
            if isinstance(endpoints, list):
                ep_set = {str(e).strip() for e in endpoints}
                if "/v1/responses" in ep_set and "/v1/chat/completions" not in ep_set:
                    return "openai_responses"

    lowered = model_clean.lower()
    if lowered.startswith("codex/") or "codex" in lowered:
        return "openai_responses"
    return None


def compute_effective_cost_usd(
    tokens: dict[str, Any] | None,
    provider: str = "",
    model: str = "",
    *,
    base_url: str | None = None,
) -> float | None:
    """Estimate cache-aware list-price USD cost from token counts for Harness Tax comparisons."""
    if not isinstance(tokens, dict):
        return None
    pricing = _lookup_model_pricing(provider, model, base_url=base_url)
    if pricing is None:
        return None
    inp = int(tokens.get("input", 0) or 0)
    outp = int(tokens.get("output", 0) or 0)
    cr = int(tokens.get("cache_read", tokens.get("cacheRead", 0)) or 0)
    cw = int(tokens.get("cache_write", tokens.get("cacheWrite", 0)) or 0)
    usd = (
        inp * pricing["input"]
        + outp * pricing["output"]
        + cr * pricing["cache_read"]
        + cw * pricing["cache_write"]
    ) / 1_000_000.0
    return round(usd, 6)


def aggregate_trial_reliability(
    trial_results: list[dict[str, Any]],
    *,
    provider: str = "",
    model: str = "",
) -> dict[str, Any]:
    """Summarize multi-trial live runs with pass@k, pass^k, cache, and Harness Tax metrics."""
    import statistics

    n = len(trial_results)
    passed = 0
    walls: list[float] = []
    turns: list[float] = []
    cache_hits: list[float] = []
    pss_vals: list[float] = []
    costs: list[float] = []
    total_collapses = 0
    for tr in trial_results:
        acc = tr.get("accuracy") or {}
        if tr.get("rc") == 0 and float(acc.get("score_pct") or 0.0) >= 100.0:
            passed += 1
        if isinstance(tr.get("wall_s"), (int, float)):
            walls.append(float(tr["wall_s"]))
        ag = tr.get("agent") or {}
        if isinstance(ag.get("turns"), (int, float)):
            turns.append(float(ag["turns"]))
        tok = ag.get("tokens") or {}
        if isinstance(tok.get("cache_hit_pct"), (int, float)):
            cache_hits.append(float(tok["cache_hit_pct"]))
        total_collapses += int(tok.get("in_session_cache_collapses", 0) or 0)
        eff_cost = compute_effective_cost_usd(tok, provider=provider, model=model)
        if eff_cost is not None:
            costs.append(eff_cost)
        proc = tr.get("proc") or {}
        if isinstance(proc.get("self_peak_pss_mb"), (int, float)):
            pss_vals.append(float(proc["self_peak_pss_mb"]))

    return {
        "trials": n,
        "passed": passed,
        "pass_rate": round(passed / n, 4) if n > 0 else 0.0,
        "pass_at_1": compute_pass_at_k(n, passed, 1),
        "pass_at_k": compute_pass_at_k(n, passed, n),
        "pass_pow_k": compute_pass_pow_k(n, passed, n),
        "median_wall_s": round(statistics.median(walls), 2) if walls else None,
        "median_turns": round(statistics.median(turns), 2) if turns else None,
        "median_cache_hit_pct": round(statistics.median(cache_hits), 1) if cache_hits else None,
        "total_cache_collapses": total_collapses,
        "median_peak_pss_mb": round(statistics.median(pss_vals), 2) if pss_vals else None,
        "median_effective_cost_usd": round(statistics.median(costs), 6) if costs else None,
    }


def bridge_pi_oauth_provider_for_pike(
    orig_home: Path,
    tmp_root: Path,
    provider: str,
    model: str,
) -> bool:
    """Bridge a Pi OAuth provider (e.g. kimi-coding) into isolated Pike temp config/credentials.

    Never modifies user ~/.config/pike or ~/.pi; writes strictly under tmp_root with mode 0600.
    """
    profile = _PI_OAUTH_PROVIDER_PROFILES.get(provider)
    if profile is None:
        return False
    pi_auth_path = orig_home / ".pi" / "agent" / "auth.json"
    if not pi_auth_path.is_file():
        return False
    try:
        pi_auth = json.loads(pi_auth_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    entry = pi_auth.get(provider) if isinstance(pi_auth, dict) else None
    if not isinstance(entry, dict) or not entry.get("access"):
        return False

    pike_agent = tmp_root / "pike-agent"
    xdg_pike = tmp_root / "home" / ".config" / "pike"
    for d in (pike_agent, xdg_pike):
        d.mkdir(parents=True, exist_ok=True)
        cfg_path = d / "config.json"
        cfg: dict[str, Any] = {}
        if cfg_path.is_file():
            try:
                loaded = json.loads(cfg_path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    cfg = loaded
            except (OSError, json.JSONDecodeError):
                cfg = {}
        providers = cfg.setdefault("providers", {})
        if provider not in providers:
            models = list(profile["models"])
            if model and not any(m.get("id") == model for m in models):
                models.append({
                    "id": model,
                    "name": model,
                    "context_window": 262144,
                    "max_output_tokens": 32768,
                    "input_modalities": ["text", "image"],
                    "reasoning_levels": ["low", "medium", "high"],
                })
            providers[provider] = {
                "protocol": profile["protocol"],
                "base_url": profile["base_url"],
                "compat": dict(profile.get("compat") or {}),
                "models": models,
            }
            cfg["default_model"] = f"{provider}/{model}" if model else cfg.get("default_model", "")
            cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")

    # Write mode-0600 OAuth credential store inside the isolated agent dir.
    os.chmod(pike_agent, 0o700)
    creds_path = pike_agent / "provider-credentials.json"
    creds_doc: dict[str, Any] = {"version": 1, "providers": {}}
    if creds_path.is_file():
        try:
            loaded = json.loads(creds_path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict) and isinstance(loaded.get("providers"), dict):
                creds_doc = loaded
        except (OSError, json.JSONDecodeError):
            pass
    expires_raw = int(entry.get("expires", 0) or 0)
    expires_sec = expires_raw // 1000 if expires_raw > 10_000_000_000 else expires_raw
    creds_doc["providers"][provider] = {
        "auth_type": "oauth",
        "access_token": str(entry["access"]),
        "refresh_token": str(entry.get("refresh") or ""),
        "expires_at_unix_sec": expires_sec,
        "token_endpoint": str(profile.get("token_endpoint") or ""),
        "client_id": str(profile.get("client_id") or ""),
        "is_subscription": True,
    }
    creds_path.write_text(json.dumps(creds_doc, indent=2) + "\n", encoding="utf-8")
    os.chmod(creds_path, 0o600)
    return True
