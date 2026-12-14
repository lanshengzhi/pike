#!/usr/bin/env python3
"""
Interactive TUI Rendering Performance Benchmark (ADR-0004): Pike Release vs Pi Clean.

Methodology:
- Real Linux PTY (pty.openpty(), initial TIOCSWINSZ 120x40, TERM=xterm-256color, COLORTERM=truecolor)
- Local loopback OpenAI-compatible HTTP SSE server (127.0.0.1:<ephemeral_port>) pushing
  100% byte-identical, strictly constant-rate SSE chunks (200 tok/s and 400 tok/s)
- Completely isolated temporary config/session dir (fresh /tmp/pike-bench-tui-*); never touches user state
- Non-blocking background PTY reader with microsecond monotonic timestamps + ANSI sequence parser
- Synchronous /proc/<pid> sampler (stat Self CPU, status VmRSS/Threads, smaps_rollup Pss, fd count)

Scenarios (serial execution):
- U1: Cold-start first screen & idle overhead (120x40, 3 runs each -> median)
- U2: High-speed streaming Markdown differential rendering (200 & 400 tok/s; fullscreen + regular)
- U3: Long-history window resize storm (20x TIOCSWINSZ + SIGWINCH @ 80ms; fullscreen + regular)
- U4: High-frequency keystroke echo (30 chars @ 40ms) + backspace/clear + clean teardown check
"""

import argparse
import fcntl
import http.server
import json
import math
import os
import pty
import re
import select
import shutil
import signal
import socketserver
import statistics
import struct
import subprocess
import sys
import termios
import threading
import time
from pathlib import Path

try:
    from .common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from .pike_protocol import convert_pi_v3_jsonl_to_pike_v4
except ImportError:  # Direct execution: python3 scripts/bench/bench_tui.py
    from common import REPO_ROOT, add_common_args, apply_common_args, isolate_home, temporary_root
    from pike_protocol import convert_pi_v3_jsonl_to_pike_v4

PIKE_BIN = str(REPO_ROOT / "build" / "release" / "pike")
PIKE_REPO = str(REPO_ROOT)
PI_BIN = shutil.which("pi") or "pi"
SRC_HISTORY_JSONL = None
TMP_ROOT = None
OUT_ROOT = REPO_ROOT / "build" / "bench" / "tui"

CLK_TCK = os.sysconf("SC_CLK_TCK")

# Regexes for ANSI escape analysis
RE_ERASE_K = re.compile(rb"\x1b\[0?K")
RE_ERASE_2K = re.compile(rb"\x1b\[2K")
RE_CURSOR_HOME = re.compile(rb"\x1b\[(?:1;1)?H")
RE_ANSI_STRIP = re.compile(
    rb"\x1b(?:\][^\x07\x1b]*(?:\x07|\x1b\\)|\[[0-?]*[ -/]*[@-~]|[@-Z\\-_])"
)


# ---------------------------------------------------------------------------
# 1. Deterministic Streaming Payload (~1,650 tokens)
# ---------------------------------------------------------------------------

def build_streaming_payload():
    """
    Build a deterministic heavy coding-agent response with:
    - Brief reasoning_content (~180 tokens)
    - Multi-level Markdown headings (#, ##, ###)
    - 60-line C++23 code block
    - TypeScript comparison code block
    - 8-column Markdown table (12 data rows, mixed EN/ZH)
    - Mixed Chinese + English prose, inline formatting, nested lists
    Tokenized deterministically into ~1,600-1,700 SSE delta chunks (1 chunk = 1 token).
    """
    reasoning = (
        "Let's analyze the terminal differential rendering architecture under high-rate streaming. "
        "First, each incoming SSE token mutates only the active tail block of the assistant transcript. "
        "Second, a line-buffered differential renderer (ADR-0004) caches rendered ANSI lines per record "
        "keyed by `(width, generation)` so historical records are never re-parsed by md4c or re-wrapped "
        "through UAX #29 grapheme segmentation. Third, in alternate-screen fullscreen mode, only changed "
        "viewport rows need `\\x1b[row;1H\\x1b[2K` updates wrapped in Synchronized Output (`\\x1b[?2026h`..`l`). "
        "Fourth, without frame coalescing (e.g. 16 ms / 60 Hz pacing), 400 tok/s streaming can trigger "
        "up to 400 full diff passes per second, increasing PTY write syscalls and byte amplification. "
        "Let's write a structured technical report with C++23 and TypeScript excerpts, an 8-column matrix, "
        "and bilingual recommendations."
    )

    content = """# 终端差分渲染引擎架构与性能分析（ADR-0004）

在高吞吐流式输出（200–400 tok/s）与长会话窗口缩放场景下，终端渲染器（TUI Renderer）的核心瓶颈在于：**Markdown 重解析开销**、**Unicode 宽度切片（Grapheme Width / CJK Wide Chars）**、**PTY 写入字节放大比** 以及 **帧合并（Frame Coalescing）策略**。

## 1. 核心架构对比：Line-Buffered Diff vs Component Tree

- **单线程 Reactor 确定性**：所有终端输入、`SIGWINCH` 信号与定时器运行在同一 `epoll` 事件循环，消除锁竞争与跨线程撕裂。
  - 缓存键设计：按 `(record_id, viewport_width, generation)` 缓存已排版 ANSI 行，历史消息零重绘。
  - 同步帧协议：使用 DEC Mode 2026（`\\x1b[?2026h` / `\\x1b[?2026l`）将整帧差异原子化提交给终端模拟器。
- **双屏幕模式语义**：
  1. `fullscreen`（默认）：启用备用屏幕（`\\x1b[?1049h`），维护固定高度视口并逐行比对 `previous_lines_[y] == screen[y]`。
  2. `regular`：保留终端原生滚动缓冲（Primary Scrollback），仅在宽度变化或视口上方内容改动时执行 `\\x1b[2J\\x1b[H\\x1b[3J` 清屏重放。

## 2. C++23 差分渲染核心实现（60 行参考内核）

```cpp
#include <algorithm>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui::bench {

struct FrameMetrics {
  std::uint64_t sync_frames{0};
  std::uint64_t dirty_lines{0};
  std::uint64_t bytes_emitted{0};
  std::uint64_t full_clears{0};
};

struct ViewportDiffConfig {
  int columns{120};
  int rows{40};
  bool use_sync_output{true};
  bool force_full_redraw{false};
};

class LineBufferedDiffKernel {
 public:
  explicit LineBufferedDiffKernel(ViewportDiffConfig cfg) : cfg_(cfg) {}

  [[nodiscard]] std::expected<std::string, int> EmitFullscreenFrame(
      std::span<const std::string> next_screen,
      int cursor_row,
      int cursor_col) {
    if (cfg_.columns < 20 || cfg_.rows < 6) {
      return std::unexpected(-22);  // EINVAL
    }
    const bool size_changed =
        (prev_cols_ != cfg_.columns || prev_rows_ != cfg_.rows);
    const bool full =
        cfg_.force_full_redraw || size_changed || prev_lines_.empty();
    cfg_.force_full_redraw = false;

    std::string out;
    out.reserve(static_cast<std::size_t>(cfg_.columns) *
                static_cast<std::size_t>(cfg_.rows) * 2 + 128);
    if (cfg_.use_sync_output) {
      out += "\\x1b[?2026h";
      ++metrics_.sync_frames;
    }
    if (full) {
      out += "\\x1b[2J\\x1b[H";
      ++metrics_.full_clears;
    }
    const int limit = std::min<int>(cfg_.rows, static_cast<int>(next_screen.size()));
    for (int y = 0; y < limit; ++y) {
      const auto idx = static_cast<std::size_t>(y);
      if (!full && idx < prev_lines_.size() && next_screen[idx] == prev_lines_[idx]) {
        continue;
      }
      out += "\\x1b[" + std::to_string(y + 1) + ";1H\\x1b[2K";
      out += next_screen[idx];
      ++metrics_.dirty_lines;
    }
    out += "\\x1b[" + std::to_string(cursor_row + 1) + ";" +
           std::to_string(cursor_col + 1) + "H\\x1b[?25h";
    if (cfg_.use_sync_output) {
      out += "\\x1b[?2026l";
    }
    prev_lines_.assign(next_screen.begin(), next_screen.end());
    prev_cols_ = cfg_.columns;
    prev_rows_ = cfg_.rows;
    metrics_.bytes_emitted += out.size();
    return out;
  }

  [[nodiscard]] const FrameMetrics& metrics() const noexcept { return metrics_; }

 private:
  ViewportDiffConfig cfg_{};
  std::vector<std::string> prev_lines_{};
  int prev_cols_{0};
  int prev_rows_{0};
  FrameMetrics metrics_{};
};

}  // namespace pike::tui::bench
```

### 2.1 TypeScript 帧合并调度对比（60 Hz Coalescing）

```ts
export class CoalescedRenderScheduler {
  private lastFlushAt = 0;
  private pending = false;
  private timer: ReturnType<typeof setTimeout> | undefined;

  constructor(private readonly minIntervalMs: number, private readonly onFlush: () => void) {}

  requestRender(): void {
    if (this.pending) return;
    this.pending = true;
    queueMicrotask(() => {
      if (this.timer !== undefined || !this.pending) return;
      const delay = Math.max(0, this.minIntervalMs - (performance.now() - this.lastFlushAt));
      this.timer = setTimeout(() => {
        this.timer = undefined;
        if (!this.pending) return;
        this.pending = false;
        this.lastFlushAt = performance.now();
        this.onFlush();
      }, delay);
    });
  }
}
```

## 3. 多维渲染指标对照矩阵（8 列 Markdown 表格）

| 场景编号 | 负载特征 (Workload) | 屏幕模式 | 帧合并策略 | 复杂度 (Diff) | 典型瓶颈 | 关键观察指标 | 预期优化方向 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| U1-Cold | 冷启空会话 `120x40` | `fullscreen` | 立即首帧 | `O(rows)` | 启动与模块加载 | `cold_start_ms` | 静态原生启动 |
| U2-200 | 恒速 `200 tok/s` 流式 | `fullscreen` | 实时 vs 16ms | `O(dirty_rows)` | Markdown 尾块重排 | `byte_amp_ratio` | 尾块增量解析 |
| U2-400 | 恒速 `400 tok/s` 流式 | `fullscreen` | 实时 vs 16ms | `O(dirty_rows)` | PTY 写频与 CPU | `self_cpu_ms` | 16ms 帧合并 |
| U2-Reg | `200/400 tok/s` 原生滚屏 | `regular` | 实时 vs 16ms | `O(tail_lines)` | 滚出视口重放 | `clear_2J / 3J` | 避免整段重放 |
| U3-FS | 300 消息 20× Resize | `fullscreen` | SIGWINCH 驱动 | `O(history_wrap)` | 全量折行重排 | `avg_bytes_resize` | 视口懒折行 |
| U3-Reg | 300 消息 20× Resize | `regular` | SIGWINCH 驱动 | `O(all_lines)` | 清屏全量重放 | `total_rewrite_B` | 抑制高频抖动 |
| U4-Key | 30 字符 `40ms` 间隔打字 | `fullscreen` | 按键即时帧 | `O(1)` 单行 | 输入区与状态栏 | `echo_p95_ms` | Dock 行缓存 |
| U4-Exit | `Ctrl+C` 清空 + `Ctrl+D` | `fullscreen` | 同步退出 | `O(teardown)` | 终端状态恢复 | `?25h / ?2004l` | RAII 严格配对 |

## 4. 工程落地建议与验证清单

1. **流式帧率控制（Frame Pacing）**：在高频 SSE Delta 到达时，将非交互驱动的 `Render()` 合并至 16 ms（60 Hz）节拍；但**键盘输入、光标移动与 Resize 事件必须旁路节流并立即渲染**，以兼顾极低交互延迟与极低流式字节放大。
2. **长历史 Resize 懒折行（Viewport-First Reflow）**：在 `fullscreen` 模式下，`TIOCSWINSZ` 后优先重排可见视口及邻近缓冲记录，将离屏历史记录的宽度重算推迟到滚动或空闲周期。
3. **首帧与退出序列审计**：检查启动阶段是否重复发送 `\\x1b[2J\\x1b[H]`，并确认退出路径配对输出 `\\x1b[?25h`、`\\x1b[?2004l`、`\\x1b[?1049l` 与 `\\x1b[<u`。

---
*Benchmark sentinel: PIKE_TUI_V5_STREAM_END_OK*
"""

    def tokenize(text: str):
        """Split text into realistic BPE LLM tokens (~5-8 ASCII chars or 2-3 CJK chars -> ~1,650 tokens total)."""
        tokens = []
        i = 0
        n = len(text)
        while i < n:
            ch = text[i]
            if ch == "\n":
                j = i + 1
                while j < n and text[j] == " " and (j - i) < 9:
                    j += 1
                tokens.append(text[i:j])
                i = j
            elif ord(ch) > 127:
                j = i + 1
                while j < n and ord(text[j]) > 127 and (j - i) < 3:
                    j += 1
                tokens.append(text[i:j])
                i = j
            elif ch.isalnum() or ch == "_":
                j = i + 1
                while j < n and (text[j].isalnum() or text[j] == "_") and (j - i) < 10:
                    j += 1
                tokens.append(text[i:j])
                i = j
            elif ch == " ":
                j = i + 1
                if j < n and (text[j].isalnum() or text[j] == "_"):
                    k = j + 1
                    while k < n and (text[k].isalnum() or text[k] == "_") and (k - j) < 10:
                        k += 1
                    tokens.append(text[i:k])
                    i = k
                else:
                    while j < n and text[j] == " " and (j - i) < 8:
                        j += 1
                    tokens.append(text[i:j])
                    i = j
            else:
                j = i + 1
                while j < n and not (text[j].isalnum() or text[j] == "_" or text[j] == "\n" or ord(text[j]) > 127) and (j - i) < 4:
                    j += 1
                tokens.append(text[i:j])
                i = j
        return tokens

    r_tokens = tokenize(reasoning)
    c_tokens = tokenize(content)

    sse_frames = []
    for idx, tok in enumerate(r_tokens):
        delta = {"reasoning_content": tok}
        if idx == 0:
            delta = {"role": "assistant", "reasoning_content": tok}
        obj = {
            "id": "chatcmpl-tui-v5",
            "object": "chat.completion.chunk",
            "created": 1733280000,
            "model": "bench-model",
            "choices": [{"index": 0, "delta": delta, "finish_reason": None}],
        }
        sse_frames.append(f"data: {json.dumps(obj, ensure_ascii=False)}\n\n".encode("utf-8"))

    for tok in c_tokens:
        obj = {
            "id": "chatcmpl-tui-v5",
            "object": "chat.completion.chunk",
            "created": 1733280000,
            "model": "bench-model",
            "choices": [{"index": 0, "delta": {"content": tok}, "finish_reason": None}],
        }
        sse_frames.append(f"data: {json.dumps(obj, ensure_ascii=False)}\n\n".encode("utf-8"))

    final_obj = {
        "id": "chatcmpl-tui-v5",
        "object": "chat.completion.chunk",
        "created": 1733280000,
        "model": "bench-model",
        "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        "usage": {
            "prompt_tokens": 32,
            "completion_tokens": len(r_tokens) + len(c_tokens),
            "total_tokens": 32 + len(r_tokens) + len(c_tokens),
        },
    }
    sse_done_tail = (
        f"data: {json.dumps(final_obj, ensure_ascii=False)}\n\n"
        "data: [DONE]\n\n"
    ).encode("utf-8")

    raw_reasoning_bytes = len(reasoning.encode("utf-8"))
    raw_content_bytes = len(content.encode("utf-8"))
    return {
        "reasoning_tokens": len(r_tokens),
        "content_tokens": len(c_tokens),
        "total_tokens": len(r_tokens) + len(c_tokens),
        "raw_reasoning_bytes": raw_reasoning_bytes,
        "raw_content_bytes": raw_content_bytes,
        "raw_total_bytes": raw_reasoning_bytes + raw_content_bytes,
        "sse_frames": sse_frames,
        "sse_done_tail": sse_done_tail,
        "total_sse_wire_bytes": sum(len(x) for x in sse_frames) + len(sse_done_tail),
    }


# ---------------------------------------------------------------------------
# 2. Constant-Rate Local Loopback OpenAI-Compatible SSE Server
# ---------------------------------------------------------------------------

class ConstantRateSSEServer:
    def __init__(self, payload):
        self.payload = payload
        self.rate_tok_s = 200.0
        self.lock = threading.Lock()
        self.last_run = None
        self.request_started_event = threading.Event()
        self.request_done_event = threading.Event()

        server_ref = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                body = json.dumps({
                    "object": "list",
                    "data": [{"id": "bench-model", "object": "model"}],
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                clen = int(self.headers.get("Content-Length", "0"))
                if clen > 0:
                    _ = self.rfile.read(clen)

                rate = server_ref.rate_tok_s
                frames = server_ref.payload["sse_frames"]
                done_tail = server_ref.payload["sse_done_tail"]

                t_req = time.monotonic()
                with server_ref.lock:
                    server_ref.last_run = {
                        "path": self.path,
                        "rate_target": rate,
                        "t_req": t_req,
                        "t_first_chunk": None,
                        "t_done_sent": None,
                        "chunks_sent": 0,
                        "error": None,
                    }
                server_ref.request_started_event.set()

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "close")
                self.end_headers()

                try:
                    t_start = time.monotonic()
                    with server_ref.lock:
                        server_ref.last_run["t_first_chunk"] = t_start
                    period = 1.0 / rate
                    for idx, raw_frame in enumerate(frames):
                        if idx > 0:
                            target = t_start + idx * period
                            rem = target - time.monotonic()
                            if rem > 0.0015:
                                time.sleep(rem - 0.0005)
                            while time.monotonic() < target:
                                pass
                        self.wfile.write(raw_frame)
                        self.wfile.flush()
                    self.wfile.write(done_tail)
                    self.wfile.flush()
                    t_done = time.monotonic()
                    with server_ref.lock:
                        server_ref.last_run["t_done_sent"] = t_done
                        server_ref.last_run["chunks_sent"] = len(frames)
                except Exception as exc:
                    with server_ref.lock:
                        server_ref.last_run["error"] = str(exc)
                        server_ref.last_run["t_done_sent"] = time.monotonic()
                finally:
                    server_ref.request_done_event.set()

        class ThreadedHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        self._srv = ThreadedHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self._srv.server_address[1]
        self._thread = threading.Thread(target=self._srv.serve_forever, daemon=True)
        self._thread.start()

    def arm(self, rate_tok_s: float):
        self.rate_tok_s = float(rate_tok_s)
        self.request_started_event.clear()
        self.request_done_event.clear()
        with self.lock:
            self.last_run = None

    def shutdown(self):
        self._srv.shutdown()
        self._srv.server_close()


# ---------------------------------------------------------------------------
# 3. /proc Sampler & ANSI Analyzer & PTY Runner
# ---------------------------------------------------------------------------

def sample_proc(pid: int):
    """Read Self CPU (ms), VmRSS (KiB), Pss (KiB), Threads, FD count from /proc/<pid>."""
    base = f"/proc/{pid}"
    try:
        with open(f"{base}/stat", "r") as f:
            stat_s = f.read()
        rp = stat_s.rfind(")")
        fields = stat_s[rp + 2 :].split()
        utime = int(fields[11])
        stime = int(fields[12])
        cpu_ms = (utime + stime) * 1000.0 / CLK_TCK

        rss_kib = 0
        threads = 0
        with open(f"{base}/status", "r") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss_kib = int(line.split()[1])
                elif line.startswith("Threads:"):
                    threads = int(line.split()[1])

        pss_kib = 0
        try:
            with open(f"{base}/smaps_rollup", "r") as f:
                for line in f:
                    if line.startswith("Pss:"):
                        pss_kib = int(line.split()[1])
                        break
        except OSError:
            pss_kib = rss_kib

        try:
            fds = len(os.listdir(f"{base}/fd"))
        except OSError:
            fds = 0

        return {
            "t": time.monotonic(),
            "cpu_ms": cpu_ms,
            "rss_kib": rss_kib,
            "pss_kib": pss_kib,
            "threads": threads,
            "fds": fds,
        }
    except OSError:
        return None


def analyze_ansi(raw: bytes):
    return {
        "total_bytes": len(raw),
        "sync_open": raw.count(b"\x1b[?2026h"),
        "sync_close": raw.count(b"\x1b[?2026l"),
        "clear_2J": raw.count(b"\x1b[2J"),
        "clear_3J": raw.count(b"\x1b[3J"),
        "cursor_home": len(RE_CURSOR_HOME.findall(raw)),
        "erase_line_K": len(RE_ERASE_K.findall(raw)),
        "erase_line_2K": len(RE_ERASE_2K.findall(raw)),
        "alt_enter": raw.count(b"\x1b[?1049h"),
        "alt_exit": raw.count(b"\x1b[?1049l"),
        "cursor_show": raw.count(b"\x1b[?25h"),
        "cursor_hide": raw.count(b"\x1b[?25l"),
        "paste_on": raw.count(b"\x1b[?2004h"),
        "paste_off": raw.count(b"\x1b[?2004l"),
        "mouse_on": raw.count(b"\x1b[?1000h"),
        "mouse_off": raw.count(b"\x1b[?1000l"),
        "kitty_push": raw.count(b"\x1b[>"),
        "kitty_pop": raw.count(b"\x1b[<u"),
    }


class PtySession:
    """Manages a child TUI process in a real Linux PTY with continuous non-blocking capture."""

    def __init__(self, cmd, cwd, env, cols=120, rows=40):
        self.cmd = cmd
        self.cwd = cwd
        self.env = env
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        fl = fcntl.fcntl(self.master, fcntl.F_GETFL)
        fcntl.fcntl(self.master, fcntl.F_SETFL, fl | os.O_NONBLOCK)

        self.t_spawn = time.monotonic()
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave,
            stdout=slave,
            stderr=slave,
            cwd=cwd,
            env=env,
            close_fds=True,
            start_new_session=True,
        )
        os.close(slave)

        self._lock = threading.Lock()
        self._events = []  # list of (t_mono, bytes)
        self._stop = threading.Event()
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

        self._proc_samples = []
        self._sampling = threading.Event()
        self._sampler = threading.Thread(target=self._sample_loop, daemon=True)
        self._sampler.start()

    def _read_loop(self):
        while not self._stop.is_set():
            try:
                r, _, _ = select.select([self.master], [], [], 0.005)
            except OSError:
                break
            if not r:
                continue
            try:
                data = os.read(self.master, 65536)
                if not data:
                    break
                now = time.monotonic()
                with self._lock:
                    self._events.append((now, data))
            except BlockingIOError:
                continue
            except OSError:
                break

    def _sample_loop(self):
        while not self._stop.is_set():
            if self._sampling.is_set() and self.proc.poll() is None:
                s = sample_proc(self.proc.pid)
                if s is not None:
                    with self._lock:
                        self._proc_samples.append(s)
            time.sleep(0.02)

    def start_proc_sampling(self):
        with self._lock:
            self._proc_samples.clear()
        s = sample_proc(self.proc.pid)
        if s is not None:
            with self._lock:
                self._proc_samples.append(s)
        self._sampling.set()

    def stop_proc_sampling(self):
        self._sampling.clear()
        s = sample_proc(self.proc.pid)
        with self._lock:
            if s is not None:
                self._proc_samples.append(s)
            return list(self._proc_samples)

    def cursor(self) -> int:
        with self._lock:
            return len(self._events)

    def slice_events(self, start_idx: int, end_idx=None):
        with self._lock:
            return list(self._events[start_idx:end_idx])

    def slice_by_time(self, t_start: float, t_end: float = None):
        with self._lock:
            out = []
            for t, d in self._events:
                if t >= t_start and (t_end is None or t <= t_end):
                    out.append((t, d))
            return out

    def write(self, data: bytes):
        os.write(self.master, data)

    def resize(self, cols: int, rows: int):
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGWINCH)
            except ProcessLookupError:
                pass

    def wait_until_quiet(self, start_idx=0, quiet_s=0.45, max_s=10.0, require_output=True):
        t0 = time.monotonic()
        while time.monotonic() - t0 < max_s:
            with self._lock:
                n = len(self._events)
                last_t = self._events[-1][0] if n > start_idx else None
            now = time.monotonic()
            if last_t is not None and (now - last_t) >= quiet_s:
                return last_t, n
            if not require_output and last_t is None and (now - t0) >= quiet_s:
                return t0, n
            if self.proc.poll() is not None and (last_t is None or (now - last_t) >= 0.15):
                return last_t or now, n
            time.sleep(0.01)
        with self._lock:
            n = len(self._events)
            last_t = self._events[-1][0] if n > start_idx else time.monotonic()
        return last_t, n

    def graceful_exit(self, timeout_s=3.0):
        idx_before = self.cursor()
        if self.proc.poll() is None:
            try:
                os.write(self.master, b"\x04")
            except OSError:
                pass
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout_s:
            if self.proc.poll() is not None:
                break
            time.sleep(0.02)
        if self.proc.poll() is None:
            try:
                os.write(self.master, b"\x03")
                time.sleep(0.1)
                os.write(self.master, b"\x03")
            except OSError:
                pass
            t1 = time.monotonic()
            while time.monotonic() - t1 < 1.5:
                if self.proc.poll() is not None:
                    break
                time.sleep(0.02)
        rc = self.proc.poll()
        if rc is None:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.proc.wait()
            rc = -9
        time.sleep(0.12)
        teardown_events = self.slice_events(idx_before)
        self.close()
        return rc, teardown_events

    def close(self):
        self._stop.set()
        self._sampling.clear()
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass
        self._reader.join(timeout=1.0)
        self._sampler.join(timeout=1.0)
        try:
            os.close(self.master)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# 4. Environment & Fixture Setup
# ---------------------------------------------------------------------------

def build_synthetic_history(path: Path) -> None:
    """Create a deterministic 300-message history without external session data."""
    session_id = "00000000-0000-4000-8000-000000000000"
    records = [{
        "type": "session", "version": 3, "id": session_id,
        "timestamp": "2024-01-01T00:00:00.000Z", "cwd": str(TMP_ROOT / "cwd"),
    }]
    parent_id = None
    for idx in range(300):
        entry_id = f"bench-{idx:04d}"
        role = "user" if idx % 2 == 0 else "assistant"
        text = (
            f"Benchmark history message {idx}. "
            "Terminal reflow must preserve Markdown, Unicode 宽度, and code formatting. "
            "`LineBufferedDiffKernel` keeps unchanged rows cached. "
        ) * 12
        message = {"role": role,
                   "content": [{"type": "text", "text": text}],
                   "timestamp": 1704067200000 + idx}
        if role == "assistant":
            # Pi's footer aggregates usage on every assistant record and
            # crashes when `input` is absent, so keep the synthetic history
            # structurally identical to a real Pi session.
            message["usage"] = {"input": 100, "output": 50, "cacheRead": 0,
                                 "cacheWrite": 0, "totalTokens": 150,
                                 "cost": {"input": 0, "output": 0, "total": 0}}
        records.append({
            "type": "message", "id": entry_id, "parentId": parent_id,
            "timestamp": "2024-01-01T00:00:00.000Z", "message": message})
        parent_id = entry_id
    path.write_text("".join(json.dumps(r, ensure_ascii=False) + "\n" for r in records), encoding="utf-8")


def setup_fixtures(port: int):
    if TMP_ROOT.exists():
        shutil.rmtree(TMP_ROOT)
    (TMP_ROOT / "pike-agent").mkdir(parents=True, exist_ok=True)
    (TMP_ROOT / "pi-agent").mkdir(parents=True, exist_ok=True)
    (TMP_ROOT / "cwd").mkdir(parents=True, exist_ok=True)

    with open(TMP_ROOT / "pike-agent" / "config.json", "w") as f:
        json.dump(
            {
                "default_model": "localbench/bench-model",
                "providers": {
                    "localbench": {
                        "protocol": "openai_chat_completions",
                        "base_url": f"http://127.0.0.1:{port}/v1",
                        "api_key_env": "BENCH_API_KEY",
                        "models": [
                            {
                                "id": "bench-model",
                                "name": "Bench Model",
                                "context_window": 128000,
                                "max_output_tokens": 16384,
                                "input_modalities": ["text"],
                                "reasoning_levels": ["low", "medium", "high"],
                            }
                        ],
                    }
                },
            },
            f,
            indent=2,
        )

    with open(TMP_ROOT / "pi-agent" / "models.json", "w") as f:
        json.dump(
            {
                "providers": {
                    "localbench": {
                        "baseUrl": f"http://127.0.0.1:{port}/v1",
                        "api": "openai-completions",
                        "apiKey": "bench-dummy-key",
                        "models": [
                            {
                                "id": "bench-model",
                                "name": "Bench Model",
                                "reasoning": True,
                                "input": ["text"],
                                "contextWindow": 128000,
                                "maxTokens": 16384,
                            }
                        ],
                    }
                }
            },
            f,
            indent=2,
        )

    kept = []
    ids = set()
    msg_count = 0
    total_bytes = 0
    history_path = TMP_ROOT / "history_300.jsonl"
    if SRC_HISTORY_JSONL is None:
        build_synthetic_history(history_path)
        source_label = "generated-300-messages"
        for line in history_path.read_text(encoding="utf-8").splitlines():
            kept.append(line)
            total_bytes += len(line.encode("utf-8")) + 1
            if json.loads(line).get("type") == "message":
                msg_count += 1
    else:
        source_label = Path(SRC_HISTORY_JSONL).name
        with open(SRC_HISTORY_JSONL, "r", encoding="utf-8") as f:
            for idx, line in enumerate(f):
                s = line.strip()
                if not s:
                    continue
                obj = json.loads(s)
                if idx == 0 and obj.get("type") == "session":
                    obj["cwd"] = str(TMP_ROOT / "cwd")
                    s = json.dumps(obj, ensure_ascii=False)
                pid = obj.get("parentId")
                if pid is not None and pid not in ids:
                    continue
                kept.append(s)
                if "id" in obj:
                    ids.add(obj["id"])
                total_bytes += len(s.encode("utf-8")) + 1
                if obj.get("type") == "message":
                    msg_count += 1
                    if msg_count >= 300:
                        break
        with open(history_path, "w", encoding="utf-8") as f:
            for s in kept:
                f.write(s + "\n")

    history_path_pike = TMP_ROOT / "history_300_v4.jsonl"
    convert_pi_v3_jsonl_to_pike_v4(history_path, history_path_pike)

    return {
        "history_path": str(history_path),
        "history_path_pike": str(history_path_pike),
        "history_lines": len(kept),
        "history_messages": msg_count,
        "history_bytes": total_bytes,
        "history_source": source_label,
    }


def make_env():
    env = os.environ.copy()
    env.pop("NO_COLOR", None)
    env.update(
        {
            "TERM": "xterm-256color",
            "COLORTERM": "truecolor",
            "BENCH_API_KEY": "bench-dummy-key",
            "PI_OFFLINE": "1",
            "PIKE_OFFLINE": "1",
        }
    )
    return env


def build_cmd(tool: str, tui_mode: str = "fullscreen", session_path: str = None):
    if tool == "pike":
        cmd = [
            PIKE_BIN,
            "--agent-dir",
            str(TMP_ROOT / "pike-agent"),
            "--tui-mode",
            tui_mode,
            "--offline",
            "--no-approve",
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            "--no-context-files",
            "--provider",
            "localbench",
            "--model",
            "bench-model",
        ]
    elif tool == "pi":
        cmd = [
            PI_BIN,
            "--agent-dir",
            str(TMP_ROOT / "pi-agent"),
            "--tui-mode",
            tui_mode,
            "--offline",
            "--no-approve",
            "--no-extensions",
            "--no-mcp",
            "--no-skills",
            "--no-prompt-templates",
            "--no-themes",
            "--no-context-files",
            "--provider",
            "localbench",
            "--model",
            "bench-model",
        ]
    else:
        raise ValueError(tool)

    if session_path is not None:
        cmd.extend(["--session", session_path])
    else:
        cmd.append("--no-session")
    return cmd


def fresh_history_copy(src_path: str, tag: str) -> str:
    dst = TMP_ROOT / f"run_{tag}.jsonl"
    shutil.copyfile(src_path, dst)
    return str(dst)


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = (len(s) - 1) * (p / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return round(s[int(k)], 3)
    return round(s[f] + (s[c] - s[f]) * (k - f), 3)


# ---------------------------------------------------------------------------
# 5. Benchmark Scenarios U1 - U4
# ---------------------------------------------------------------------------

def run_u1_single(tool: str, tui_mode: str = "fullscreen"):
    cmd = build_cmd(tool, tui_mode=tui_mode, session_path=None)
    sess = PtySession(cmd, cwd=str(TMP_ROOT / "cwd"), env=make_env(), cols=120, rows=40)
    try:
        t_last, end_idx = sess.wait_until_quiet(start_idx=0, quiet_s=0.45, max_s=8.0)
        events = sess.slice_events(0, end_idx)
        raw = b"".join(d for _, d in events)
        first_byte_ms = ((events[0][0] - sess.t_spawn) * 1000.0) if events else -1.0
        cold_start_ms = (t_last - sess.t_spawn) * 1000.0

        time.sleep(0.30)
        idle_s = sample_proc(sess.proc.pid)
        rc, _ = sess.graceful_exit()

        ansi = analyze_ansi(raw)
        return {
            "cold_start_ms": round(cold_start_ms, 2),
            "first_byte_ms": round(first_byte_ms, 2),
            "first_screen_bytes": ansi["total_bytes"],
            "pty_chunks": len(events),
            "sync_frames": ansi["sync_open"],
            "clear_2J": ansi["clear_2J"],
            "alt_enter": ansi["alt_enter"],
            "idle_rss_mib": round(idle_s["rss_kib"] / 1024.0, 2) if idle_s else 0.0,
            "idle_pss_mib": round(idle_s["pss_kib"] / 1024.0, 2) if idle_s else 0.0,
            "idle_threads": idle_s["threads"] if idle_s else 0,
            "idle_fds": idle_s["fds"] if idle_s else 0,
            "idle_cpu_ms": round(idle_s["cpu_ms"], 2) if idle_s else 0.0,
            "exit_rc": rc,
        }
    finally:
        sess.close()


def run_u2_single(tool: str, rate_tok_s: int, server: ConstantRateSSEServer, payload, tui_mode: str = "fullscreen"):
    server.arm(rate_tok_s)
    cmd = build_cmd(tool, tui_mode=tui_mode, session_path=None)
    sess = PtySession(cmd, cwd=str(TMP_ROOT / "cwd"), env=make_env(), cols=120, rows=40)
    try:
        sess.wait_until_quiet(start_idx=0, quiet_s=0.45, max_s=8.0)

        sess.write(b"render benchmark")
        time.sleep(0.12)
        pre_s = sample_proc(sess.proc.pid)
        sess.start_proc_sampling()
        idx_before_enter = sess.cursor()
        sess.write(b"\r")

        assert server.request_started_event.wait(timeout=8.0), f"{tool} never sent POST /v1/chat/completions"
        assert server.request_done_event.wait(timeout=30.0), f"{tool} SSE stream timed out"

        with server.lock:
            srv_info = dict(server.last_run)

        t_last_pty, end_idx = sess.wait_until_quiet(
            start_idx=idx_before_enter, quiet_s=0.60, max_s=10.0
        )
        samples = sess.stop_proc_sampling()
        post_s = samples[-1] if samples else sample_proc(sess.proc.pid)

        stream_events = sess.slice_by_time(srv_info["t_req"], t_last_pty + 0.001)
        raw = b"".join(d for _, d in stream_events)
        ansi = analyze_ansi(raw)
        plain = RE_ANSI_STRIP.sub(b"", raw).decode("utf-8", "replace")

        stream_wall_s = max(0.001, srv_info["t_done_sent"] - srv_info["t_first_chunk"])
        achieved_tok_s = srv_info["chunks_sent"] / stream_wall_s
        active_wall_ms = max(1.0, (t_last_pty - srv_info["t_req"]) * 1000.0)
        tail_settle_ms = (t_last_pty - srv_info["t_done_sent"]) * 1000.0

        cpu_start = pre_s["cpu_ms"] if pre_s else 0.0
        cpu_end = post_s["cpu_ms"] if post_s else cpu_start
        self_cpu_ms = max(0.0, cpu_end - cpu_start)
        avg_cpu_pct = (self_cpu_ms / active_wall_ms) * 100.0

        rss_pre = (pre_s["rss_kib"] / 1024.0) if pre_s else 0.0
        pss_pre = (pre_s["pss_kib"] / 1024.0) if pre_s else 0.0
        peak_rss = max((s["rss_kib"] for s in samples), default=0) / 1024.0
        peak_pss = max((s["pss_kib"] for s in samples), default=0) / 1024.0

        rc, _ = sess.graceful_exit()

        raw_text_bytes = payload["raw_total_bytes"]
        return {
            "rate_target_tok_s": rate_tok_s,
            "achieved_tok_s": round(achieved_tok_s, 2),
            "stream_wall_ms": round(stream_wall_s * 1000.0, 2),
            "active_wall_ms": round(active_wall_ms, 2),
            "total_ansi_bytes": ansi["total_bytes"],
            "raw_text_bytes": raw_text_bytes,
            "byte_amp_ratio": round(ansi["total_bytes"] / raw_text_bytes, 2),
            "pty_chunks": len(stream_events),
            "sync_frames": ansi["sync_open"],
            "clear_2J": ansi["clear_2J"],
            "clear_3J": ansi["clear_3J"],
            "cursor_home": ansi["cursor_home"],
            "erase_line_K": ansi["erase_line_K"],
            "erase_line_2K": ansi["erase_line_2K"],
            "self_cpu_ms": round(self_cpu_ms, 2),
            "avg_cpu_pct": round(avg_cpu_pct, 2),
            "pre_rss_mib": round(rss_pre, 2),
            "peak_rss_mib": round(peak_rss, 2),
            "delta_rss_mib": round(peak_rss - rss_pre, 2),
            "pre_pss_mib": round(pss_pre, 2),
            "peak_pss_mib": round(peak_pss, 2),
            "delta_pss_mib": round(peak_pss - pss_pre, 2),
            "tail_settle_ms": round(tail_settle_ms, 2),
            "sentinel_rendered": "PIKE_TUI_V5_STREAM_END_OK" in plain,
            "reasoning_rendered": "differential rendering" in plain,
            "cpp_rendered": "LineBufferedDiffKernel" in plain,
            "table_rendered": "U2-400" in plain,
            "server_error": srv_info["error"],
            "exit_rc": rc,
        }
    finally:
        sess.close()


def run_u3_single(tool: str, history_path: str, tag: str, tui_mode: str = "fullscreen"):
    run_sess_path = fresh_history_copy(history_path, f"u3_{tool}_{tui_mode}_{tag}")
    cmd = build_cmd(tool, tui_mode=tui_mode, session_path=run_sess_path)
    sess = PtySession(cmd, cwd=str(TMP_ROOT / "cwd"), env=make_env(), cols=120, rows=40)
    try:
        t_loaded, load_idx = sess.wait_until_quiet(start_idx=0, quiet_s=0.60, max_s=15.0)
        history_load_ms = (t_loaded - sess.t_spawn) * 1000.0
        time.sleep(0.20)

        pre_s = sample_proc(sess.proc.pid)
        sess.start_proc_sampling()
        idx_before = sess.cursor()
        t_storm_start = time.monotonic()

        cycle = [(80, 24), (160, 50), (100, 30), (70, 20), (120, 40)]
        schedule = cycle * 4
        for step_idx, (cols, rows) in enumerate(schedule):
            target_t = t_storm_start + step_idx * 0.080
            rem = target_t - time.monotonic()
            if rem > 0:
                time.sleep(rem)
            sess.resize(cols, rows)

        t_last_pty, end_idx = sess.wait_until_quiet(
            start_idx=idx_before, quiet_s=0.55, max_s=10.0
        )
        samples = sess.stop_proc_sampling()
        post_s = samples[-1] if samples else sample_proc(sess.proc.pid)
        alive_after = sess.proc.poll() is None

        events = sess.slice_events(idx_before, end_idx)
        raw = b"".join(d for _, d in events)
        ansi = analyze_ansi(raw)

        storm_wall_ms = max(1.0, (t_last_pty - t_storm_start) * 1000.0)
        cpu_start = pre_s["cpu_ms"] if pre_s else 0.0
        cpu_end = post_s["cpu_ms"] if post_s else cpu_start
        self_cpu_ms = max(0.0, cpu_end - cpu_start)
        avg_cpu_pct = (self_cpu_ms / storm_wall_ms) * 100.0

        rss_pre = (pre_s["rss_kib"] / 1024.0) if pre_s else 0.0
        pss_pre = (pre_s["pss_kib"] / 1024.0) if pre_s else 0.0
        peak_rss = max((s["rss_kib"] for s in samples), default=0) / 1024.0
        peak_pss = max((s["pss_kib"] for s in samples), default=0) / 1024.0

        rc, _ = sess.graceful_exit()

        return {
            "history_load_ms": round(history_load_ms, 2),
            "resize_count": len(schedule),
            "storm_wall_ms": round(storm_wall_ms, 2),
            "total_rewrite_bytes": ansi["total_bytes"],
            "avg_bytes_per_resize": round(ansi["total_bytes"] / len(schedule), 1),
            "pty_chunks": len(events),
            "sync_frames": ansi["sync_open"],
            "clear_2J": ansi["clear_2J"],
            "clear_3J": ansi["clear_3J"],
            "erase_line_2K": ansi["erase_line_2K"],
            "erase_line_K": ansi["erase_line_K"],
            "self_cpu_ms": round(self_cpu_ms, 2),
            "avg_cpu_pct": round(avg_cpu_pct, 2),
            "pre_rss_mib": round(rss_pre, 2),
            "peak_rss_mib": round(peak_rss, 2),
            "rss_swing_mib": round(peak_rss - rss_pre, 2),
            "pre_pss_mib": round(pss_pre, 2),
            "peak_pss_mib": round(peak_pss, 2),
            "pss_swing_mib": round(peak_pss - pss_pre, 2),
            "alive_after_storm": alive_after,
            "exit_rc": rc,
        }
    finally:
        sess.close()


def run_u4_single(tool: str, history_path: str, tag: str, tui_mode: str = "fullscreen"):
    run_sess_path = fresh_history_copy(history_path, f"u4_{tool}_{tui_mode}_{tag}")
    cmd = build_cmd(tool, tui_mode=tui_mode, session_path=run_sess_path)
    sess = PtySession(cmd, cwd=str(TMP_ROOT / "cwd"), env=make_env(), cols=120, rows=40)
    try:
        sess.wait_until_quiet(start_idx=0, quiet_s=0.60, max_s=15.0)
        time.sleep(0.20)

        text = "benchmarking_tui_key_latency_0"  # 30 chars
        assert len(text) == 30

        key_latencies_ms = []
        key_bytes = []
        key_frames = []
        chars_echoed = 0

        for ch in text:
            idx0 = sess.cursor()
            t_send = time.monotonic()
            sess.write(ch.encode("ascii"))

            first_t = None
            deadline = t_send + 0.040
            while time.monotonic() < deadline:
                evs = sess.slice_events(idx0)
                if evs and first_t is None:
                    first_t = evs[0][0]
                time.sleep(0.0005)

            evs = sess.slice_events(idx0)
            raw_k = b"".join(d for _, d in evs)
            if first_t is not None:
                key_latencies_ms.append((first_t - t_send) * 1000.0)
            key_bytes.append(len(raw_k))
            key_frames.append(raw_k.count(b"\x1b[?2026h"))
            if ch.encode("ascii") in raw_k:
                chars_echoed += 1

        bs_bytes = []
        bs_latencies_ms = []
        for _ in range(5):
            idx0 = sess.cursor()
            t_send = time.monotonic()
            sess.write(b"\x7f")
            first_t = None
            deadline = t_send + 0.040
            while time.monotonic() < deadline:
                evs = sess.slice_events(idx0)
                if evs and first_t is None:
                    first_t = evs[0][0]
                time.sleep(0.0005)
            evs = sess.slice_events(idx0)
            raw_bs = b"".join(d for _, d in evs)
            if first_t is not None:
                bs_latencies_ms.append((first_t - t_send) * 1000.0)
            bs_bytes.append(len(raw_bs))

        idx_c = sess.cursor()
        sess.write(b"\x03")
        sess.wait_until_quiet(start_idx=idx_c, quiet_s=0.25, max_s=1.0, require_output=False)
        ctrlc_raw = b"".join(d for _, d in sess.slice_events(idx_c))
        alive_after_ctrlc = sess.proc.poll() is None

        rc, teardown_events = sess.graceful_exit(timeout_s=4.0)
        teardown_raw = b"".join(d for _, d in teardown_events)
        td_ansi = analyze_ansi(teardown_raw)

        return {
            "chars_sent": len(text),
            "chars_echoed": chars_echoed,
            "latencies_captured": len(key_latencies_ms),
            "echo_p50_ms": pct(key_latencies_ms, 50),
            "echo_p95_ms": pct(key_latencies_ms, 95),
            "echo_max_ms": round(max(key_latencies_ms), 3) if key_latencies_ms else 0.0,
            "echo_mean_ms": round(statistics.mean(key_latencies_ms), 3) if key_latencies_ms else 0.0,
            "avg_bytes_per_key": round(statistics.mean(key_bytes), 1),
            "median_bytes_per_key": round(statistics.median(key_bytes), 1),
            "max_bytes_per_key": max(key_bytes) if key_bytes else 0,
            "avg_frames_per_key": round(statistics.mean(key_frames), 2),
            "bs_avg_bytes": round(statistics.mean(bs_bytes), 1),
            "bs_p50_ms": pct(bs_latencies_ms, 50),
            "ctrlc_clear_bytes": len(ctrlc_raw),
            "alive_after_ctrlc": alive_after_ctrlc,
            "exit_rc": rc,
            "teardown_bytes": len(teardown_raw),
            "teardown_checks": {
                "cursor_show_25h": td_ansi["cursor_show"] > 0,
                "paste_off_2004l": td_ansi["paste_off"] > 0,
                "alt_exit_1049l": td_ansi["alt_exit"] > 0,
                "mouse_off_1000l": td_ansi["mouse_off"] > 0,
                "kitty_pop": td_ansi["kitty_pop"] > 0,
            },
            "per_key_bytes_sample": key_bytes[:10],
            "per_key_latency_ms_sample": [round(x, 2) for x in key_latencies_ms[:10]],
        }
    finally:
        sess.close()


# ---------------------------------------------------------------------------
# 6. Aggregation Helpers & Main Runner
# ---------------------------------------------------------------------------

def aggregate_numeric(runs):
    if not runs:
        return {}
    agg = {}
    keys = runs[0].keys()
    for k in keys:
        vals = [r[k] for r in runs]
        if all(isinstance(v, bool) for v in vals):
            agg[k] = all(vals)
        elif all(isinstance(v, (int, float)) for v in vals):
            agg[k] = round(statistics.median(vals), 2)
    return agg


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "tui")
    parser.add_argument(
        "--history-jsonl",
        default=os.environ.get("PIKE_BENCH_TUI_HISTORY"),
        help="Optional source history; default generates a synthetic 300-message fixture",
    )
    return parser.parse_args(argv)


def main(argv=None):
    global TMP_ROOT, SRC_HISTORY_JSONL
    args = parse_args(argv)
    apply_common_args(sys.modules[__name__], args)
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-tui-")
    SRC_HISTORY_JSONL = str(Path(args.history_jsonl).expanduser().resolve()) if args.history_jsonl else None
    OUT_ROOT.mkdir(parents=True, exist_ok=True)
    payload = build_streaming_payload()
    print(
        f"[setup] Streaming payload: {payload['total_tokens']} tokens "
        f"(reasoning={payload['reasoning_tokens']}, content={payload['content_tokens']}), "
        f"raw_text={payload['raw_total_bytes']} B, sse_wire={payload['total_sse_wire_bytes']} B",
        flush=True,
    )

    server = ConstantRateSSEServer(payload)
    print(f"[setup] Loopback SSE server listening on http://127.0.0.1:{server.port}/v1", flush=True)

    try:
        fixtures = setup_fixtures(server.port)
        isolate_home(TMP_ROOT)
        print(
            f"[setup] Shared history JSONL: {fixtures['history_messages']} messages, "
            f"{fixtures['history_lines']} lines, {fixtures['history_bytes']/1e6:.2f} MB",
            flush=True,
        )

        pike_ver = subprocess.check_output([PIKE_BIN, "--version"], text=True).strip()
        pike_sha = subprocess.check_output(["git", "-C", PIKE_REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
        pi_ver = subprocess.check_output([PI_BIN, "--version"], text=True).strip()

        results = {
            "env": {
                "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
                "pike_bin": PIKE_BIN,
                "pike_version": pike_ver,
                "pike_git_sha": pike_sha,
                "pi_bin": PI_BIN,
                "pi_version": pi_ver,
                "pty_initial_size": "120x40",
                "term": "xterm-256color",
                "colorterm": "truecolor",
                "default_tui_mode": {"pike": "fullscreen", "pi": "fullscreen"},
                "exit_key": "Ctrl+D (0x04)",
                "sse_server": f"127.0.0.1:{server.port}",
                "streaming_payload": {
                    "reasoning_tokens": payload["reasoning_tokens"],
                    "content_tokens": payload["content_tokens"],
                    "total_tokens": payload["total_tokens"],
                    "raw_reasoning_bytes": payload["raw_reasoning_bytes"],
                    "raw_content_bytes": payload["raw_content_bytes"],
                    "raw_total_bytes": payload["raw_total_bytes"],
                    "total_sse_wire_bytes": payload["total_sse_wire_bytes"],
                },
                "history_fixture": fixtures,
            },
            "u1_cold_start": {},
            "u2_streaming": {},
            "u2_streaming_regular": {},
            "u3_resize_storm": {},
            "u3_resize_storm_regular": {},
            "u4_keystroke_echo": {},
        }

        print("\n=== U1: Cold-Start First Screen & Idle Overhead (3 runs, fullscreen 120x40) ===", flush=True)
        for tool in ("pike", "pi"):
            runs = []
            for r in range(3):
                m = run_u1_single(tool, tui_mode="fullscreen")
                runs.append(m)
                print(f"  [U1 {tool} #{r+1}] cold={m['cold_start_ms']}ms first_b={m['first_screen_bytes']}B "
                      f"rss={m['idle_rss_mib']}MiB pss={m['idle_pss_mib']}MiB thr={m['idle_threads']} fd={m['idle_fds']}", flush=True)
            results["u1_cold_start"][tool] = {"median": aggregate_numeric(runs), "runs": runs}

        print("\n=== U2: High-Speed Streaming Markdown (fullscreen default, 2 runs each) ===", flush=True)
        for rate in (200, 400):
            rk = f"{rate}_tok_s"
            results["u2_streaming"][rk] = {}
            for tool in ("pike", "pi"):
                runs = []
                for r in range(2):
                    m = run_u2_single(tool, rate, server, payload, tui_mode="fullscreen")
                    runs.append(m)
                    print(f"  [U2-FS {rate}t/s {tool} #{r+1}] ansi={m['total_ansi_bytes']}B amp={m['byte_amp_ratio']}x "
                          f"sync={m['sync_frames']} 2J={m['clear_2J']} 2K={m['erase_line_2K']} K={m['erase_line_K']} "
                          f"cpu={m['self_cpu_ms']}ms ({m['avg_cpu_pct']}%) peak_pss={m['peak_pss_mib']}MiB "
                          f"tail={m['tail_settle_ms']}ms ok={m['sentinel_rendered']}", flush=True)
                results["u2_streaming"][rk][tool] = {"median": aggregate_numeric(runs), "runs": runs}

        print("\n=== U2 Bonus: Streaming Markdown in --tui-mode regular (1 run each) ===", flush=True)
        for rate in (200, 400):
            rk = f"{rate}_tok_s"
            results["u2_streaming_regular"][rk] = {}
            for tool in ("pike", "pi"):
                m = run_u2_single(tool, rate, server, payload, tui_mode="regular")
                print(f"  [U2-REG {rate}t/s {tool}] ansi={m['total_ansi_bytes']}B amp={m['byte_amp_ratio']}x "
                      f"sync={m['sync_frames']} 2J={m['clear_2J']} 3J={m['clear_3J']} 2K={m['erase_line_2K']} "
                      f"cpu={m['self_cpu_ms']}ms ({m['avg_cpu_pct']}%) tail={m['tail_settle_ms']}ms ok={m['sentinel_rendered']}", flush=True)
                results["u2_streaming_regular"][rk][tool] = m

        print("\n=== U3: Long-History 20x Resize Storm (fullscreen default, 2 runs each) ===", flush=True)
        for tool in ("pike", "pi"):
            hpath = fixtures["history_path_pike"] if tool == "pike" else fixtures["history_path"]
            runs = []
            for r in range(2):
                m = run_u3_single(tool, hpath, f"r{r+1}", tui_mode="fullscreen")
                runs.append(m)
                print(f"  [U3-FS {tool} #{r+1}] load={m['history_load_ms']}ms total={m['total_rewrite_bytes']}B "
                      f"avg/resize={m['avg_bytes_per_resize']}B sync={m['sync_frames']} 2J={m['clear_2J']} "
                      f"cpu={m['self_cpu_ms']}ms peak_pss={m['peak_pss_mib']}MiB swing_pss={m['pss_swing_mib']}MiB rc={m['exit_rc']}", flush=True)
            results["u3_resize_storm"][tool] = {"median": aggregate_numeric(runs), "runs": runs}

        print("\n=== U3 Bonus: 20x Resize Storm in --tui-mode regular (1 run each) ===", flush=True)
        for tool in ("pike", "pi"):
            hpath = fixtures["history_path_pike"] if tool == "pike" else fixtures["history_path"]
            m = run_u3_single(tool, hpath, "reg", tui_mode="regular")
            print(f"  [U3-REG {tool}] load={m['history_load_ms']}ms total={m['total_rewrite_bytes']}B "
                  f"avg/resize={m['avg_bytes_per_resize']}B sync={m['sync_frames']} 2J={m['clear_2J']} 3J={m['clear_3J']} "
                  f"cpu={m['self_cpu_ms']}ms peak_pss={m['peak_pss_mib']}MiB rc={m['exit_rc']}", flush=True)
            results["u3_resize_storm_regular"][tool] = m

        print("\n=== U4: High-Frequency Keystroke Echo & Cleanup (fullscreen, 2 runs each) ===", flush=True)
        for tool in ("pike", "pi"):
            hpath = fixtures["history_path_pike"] if tool == "pike" else fixtures["history_path"]
            runs = []
            for r in range(2):
                m = run_u4_single(tool, hpath, f"r{r+1}", tui_mode="fullscreen")
                runs.append(m)
                print(f"  [U4 {tool} #{r+1}] echoed={m['chars_echoed']}/30 p50={m['echo_p50_ms']}ms p95={m['echo_p95_ms']}ms "
                      f"avg_B/key={m['avg_bytes_per_key']}B bs_B={m['bs_avg_bytes']}B ctrlc_B={m['ctrlc_clear_bytes']}B "
                      f"rc={m['exit_rc']} td={m['teardown_checks']}", flush=True)
            results["u4_keystroke_echo"][tool] = {
                "median": aggregate_numeric(runs),
                "teardown_checks": runs[0]["teardown_checks"],
                "runs": runs,
            }

        summary_path = OUT_ROOT / "summary.json"
        with open(summary_path, "w") as f:
            json.dump(results, f, indent=2, ensure_ascii=False)
        print(f"\n[done] Wrote {summary_path}", flush=True)

    finally:
        server.shutdown()
        shutil.rmtree(TMP_ROOT, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
