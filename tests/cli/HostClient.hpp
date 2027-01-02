#pragma once

#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::test {

// Returns PIKE_BIN if set in the environment, otherwise the built test binary.
[[nodiscard]] inline std::string ResolveHostTestPikeBin() {
  if (const char* env_bin = std::getenv("PIKE_BIN");
      env_bin != nullptr && env_bin[0] != '\0') {
    return std::string{env_bin};
  }
  return std::string{PikeBin()};
}

// One OpenAI Chat Completions SSE turn that answers with `text` and stops.
[[nodiscard]] inline std::string MakeMockSimpleText(std::string_view text) {
  pike::json::Writer w;
  w.Elem(text);
  return R"(data: {"id":"t1","choices":[{"index":0,"delta":{"role":"assistant","content":)" +
         w.Finish() +
         R"(},"finish_reason":"stop"}],"usage":{"prompt_tokens":30,"completion_tokens":10,"total_tokens":40}})"
         "\n\ndata: [DONE]\n\n";
}

// Validates that `key` is strictly snake_case: `^[a-z][a-z0-9_]*$`.
[[nodiscard]] inline bool IsStrictSnakeCase(std::string_view key) noexcept {
  if (key.empty()) return false;
  if (key[0] < 'a' || key[0] > 'z') return false;
  for (const char c : key) {
    const bool ok =
        (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    if (!ok) return false;
  }
  return true;
}

// Keys whose object values are user/external maps (HTTP headers, env vars,
// arbitrary tool schemas/arguments) where keys are external identifiers rather
// than Pike wire-protocol field names.
[[nodiscard]] inline bool IsExternalMapKey(std::string_view key) noexcept {
  return key == "headers" || key == "env" || key == "env_overrides" ||
         key == "tool_rules" || key == "tool_exposure" ||
         key == "mcp_server_rules" || key == "properties" ||
         key == "input_schema" || key == "requested_schema" ||
         key == "content" || key == "arguments";
}

inline void AssertJsonViewSnakeCase(pike::json::View val,
                                    std::string_view context,
                                    bool skip_object_keys = false) {
  if (val.IsObject()) {
    for (auto it = val.ObjectIter(); it.Next();) {
      const std::string_view k = it.Key();
      if (!skip_object_keys) {
        CAPTURE(context);
        CAPTURE(k);
        CHECK(IsStrictSnakeCase(k));
      }
      AssertJsonViewSnakeCase(it.Value(), context, IsExternalMapKey(k));
    }
  } else if (val.IsArray()) {
    for (auto it = val.ArrayIter(); it.Next();) {
      AssertJsonViewSnakeCase(it.Value(), context, false);
    }
  }
}

inline void AssertJsonLineSnakeCase(std::string_view line) {
  const auto doc = pike::json::ParseDoc(line);
  CAPTURE(line);
  REQUIRE(doc.has_value());
  REQUIRE(doc->Root().IsObject());
  AssertJsonViewSnakeCase(doc->Root(), line, false);
}

struct RecordedHostFrame {
  std::string dir{};   // "c2s" or "s2c"
  std::string line{};  // raw JSON object line
};

// Reusable async Host Protocol client over either a `pike --mode host`
// subprocess (stdio) or a Resident Daemon `AF_UNIX` connection. Pumps the
// caller's `EventLoop` so in-process loopback HTTP/MCP servers make progress.
class HostTestClient {
 public:
  explicit HostTestClient(pike::EventLoop& loop) : loop_(loop), procs_(loop) {}

  ~HostTestClient() { Close(); }

  HostTestClient(const HostTestClient&) = delete;
  HostTestClient& operator=(const HostTestClient&) = delete;

  bool SpawnStdio(const std::vector<std::string>& args,
                  const std::vector<std::string>& env, const std::string& cwd,
                  bool inherit_environment = true) {
    std::vector<std::string> argv;
    argv.push_back(ResolveHostTestPikeBin());
    argv.insert(argv.end(), args.begin(), args.end());

    pike::ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cwd;
    cfg.inherit_environment = inherit_environment;
    cfg.stdin_pipe = true;
    cfg.retain_output = false;
    cfg.termination_grace = std::chrono::milliseconds{200};
    for (const std::string& kv : env) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }

    auto spawned = procs_.Spawn(
        std::move(argv), std::move(cfg),
        [this](pike::ProcDriver::Stream stream, std::string_view chunk) {
          if (stream == pike::ProcDriver::Stream::kStdout) {
            OnStdoutChunk(chunk);
          } else {
            stderr_text_.append(chunk);
          }
        },
        [this](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
          proc_outcome_ = outcome;
          proc_op_ = 0U;
          eof_ = true;
          CompleteWaiter();
        });
    if (!spawned.has_value()) {
      last_error_ = spawned.error().Format();
      return false;
    }
    proc_op_ = *spawned;
    has_proc_ = true;
    return true;
  }

  bool ConnectUnix(std::string_view socket_path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
      last_error_ = "socket path too long";
      return false;
    }
    std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
    addr.sun_path[socket_path.size()] = '\0';

    pike::UniqueFd fd{
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd.Valid()) {
      last_error_ = std::strerror(errno);
      return false;
    }
    const int rc = ::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                             sizeof(addr));
    if (rc != 0 && errno != EINPROGRESS) {
      last_error_ = std::strerror(errno);
      return false;
    }
    if (rc != 0) {
      const pike::OpId op = loop_.CreateOp();
      if (!loop_
               .RegisterFd(fd.Get(), EPOLLOUT,
                           [this, op](std::uint32_t) { loop_.Complete(op); })
               .has_value()) {
        return false;
      }
      const auto st =
          loop_.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{5});
      (void)loop_.RemoveFd(fd.Get());
      if (!st.has_value()) {
        last_error_ = "connect timeout";
        return false;
      }
      int so_err = 0;
      socklen_t len = sizeof(so_err);
      if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 ||
          so_err != 0) {
        last_error_ = std::strerror(so_err != 0 ? so_err : errno);
        return false;
      }
    }

    sock_fd_ = std::move(fd);
    const auto reg = loop_.RegisterFd(
        sock_fd_.Get(), EPOLLIN | EPOLLRDHUP,
        [this](std::uint32_t events) { OnUnixEvents(events); });
    if (!reg.has_value()) {
      sock_fd_.Close();
      last_error_ = reg.error().Format();
      return false;
    }
    sock_registered_ = true;
    return true;
  }

  void SendLine(std::string_view json_line, bool record = true) {
    if (record) {
      // Goes before the frames the test has not read yet. Otherwise its place
      // would depend on how many of them happened to arrive before this send.
      const auto unread = static_cast<std::ptrdiff_t>(inbox_.size());
      transcript_.insert(transcript_.end() - unread,
                         {.dir = "c2s", .line = std::string{json_line}});
    }
    if (has_proc_) {
      REQUIRE(proc_op_ != 0U);
      stdin_pending_.append(json_line);
      stdin_pending_.push_back('\n');
      FlushProcStdin();
      return;
    }
    REQUIRE(sock_fd_.Valid());
    const auto st = sock_framer_.EnqueueLine(json_line);
    REQUIRE(st.has_value());
    FlushUnixWrite();
  }

  void SendRequest(
      std::string_view id, std::string_view command,
      const std::function<void(pike::json::Writer&)>& write_params = {}) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "request");
    w.Field("id", id);
    w.Field("command", command);
    if (write_params) {
      w.BeginObject("params");
      write_params(w);
      w.EndObject();
    }
    w.EndObject();
    SendLine(w.Finish());
  }

  void SendHostResponseOk(
      std::string_view id,
      const std::function<void(pike::json::Writer&)>& write_result) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "host_response");
    w.Field("id", id);
    w.Field("ok", true);
    w.BeginObject("result");
    if (write_result) write_result(w);
    w.EndObject();
    w.EndObject();
    SendLine(w.Finish());
  }

  void SendHostResponseError(std::string_view id, std::string_view error) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "host_response");
    w.Field("id", id);
    w.Field("ok", false);
    w.Field("error", error);
    w.EndObject();
    SendLine(w.Finish());
  }

  void CloseStdin() {
    if (has_proc_) {
      close_stdin_after_flush_ = true;
      FlushProcStdin();
    } else if (sock_fd_.Valid()) {
      (void)::shutdown(sock_fd_.Get(), SHUT_WR);
    }
  }

  // Abruptly drops the socket or cancels the child process without graceful
  // EOF.
  void AbruptClose() {
    if (sock_registered_ && sock_fd_.Valid()) {
      (void)loop_.RemoveFd(sock_fd_.Get());
      sock_registered_ = false;
    }
    sock_fd_.Close();
    if (has_proc_ && proc_op_ != 0U) {
      (void)procs_.Cancel(proc_op_);
    }
    eof_ = true;
    CompleteWaiter();
  }

  void Close() {
    if (sock_registered_ && sock_fd_.Valid()) {
      (void)loop_.RemoveFd(sock_fd_.Get());
      sock_registered_ = false;
    }
    sock_fd_.Close();
    if (has_proc_ && !proc_outcome_.has_value()) {
      if (proc_op_ != 0U) {
        CloseStdin();
        (void)WaitForExit(std::chrono::seconds{3});
        if (!proc_outcome_.has_value() && proc_op_ != 0U) {
          (void)procs_.Cancel(proc_op_);
          (void)WaitForExit(std::chrono::seconds{3});
        }
      }
    }
  }

  [[nodiscard]] std::optional<std::string> ReadNextLine(
      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    const auto deadline = pike::EventLoop::Now() + timeout;
    while (inbox_.empty()) {
      if (eof_) return std::nullopt;
      wait_op_ = loop_.CreateOp();
      const auto st = loop_.RunUntil(wait_op_, deadline);
      wait_op_ = 0U;
      if (!st.has_value()) {
        return std::nullopt;
      }
    }
    std::string line = std::move(inbox_.front());
    inbox_.pop_front();
    return line;
  }

  // Reads lines until `pred(root)` returns true; returns the matching
  // line and appends all scanned lines to `out_lines` if non-null.
  [[nodiscard]] std::optional<std::string> ReadUntil(
      const std::function<bool(pike::json::View)>& pred,
      std::vector<std::string>* out_lines = nullptr,
      std::chrono::milliseconds timeout = std::chrono::seconds{10},
      bool check_snake_case = true) {
    const auto deadline = pike::EventLoop::Now() + timeout;
    for (;;) {
      const auto now = pike::EventLoop::Now();
      if (now >= deadline) return std::nullopt;
      const auto rem =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      auto line =
          ReadNextLine(rem.count() > 0 ? rem : std::chrono::milliseconds{1});
      if (!line.has_value()) return std::nullopt;
      if (check_snake_case) {
        AssertJsonLineSnakeCase(*line);
      }
      if (out_lines != nullptr) out_lines->push_back(*line);
      const auto doc = pike::json::ParseDoc(*line);
      if (doc.has_value() && doc->Root().IsObject() && pred(doc->Root())) {
        return line;
      }
    }
  }

  [[nodiscard]] std::string WaitResponse(
      std::string_view id, std::vector<std::string>* skipped = nullptr,
      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    auto line = ReadUntil(
        [id](pike::json::View root) {
          return root.GetString("type") == "response" &&
                 root.GetString("id") == id;
        },
        skipped, timeout);
    CAPTURE(id);
    CAPTURE(stderr_text_);
    REQUIRE(line.has_value());
    if (!line.has_value()) return "{}";
    return *line;
  }

  [[nodiscard]] std::string WaitEvent(
      std::string_view event_name, std::vector<std::string>* skipped = nullptr,
      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    auto line = ReadUntil(
        [event_name](pike::json::View root) {
          return root.GetString("type") == "event" &&
                 root.GetString("event") == event_name;
        },
        skipped, timeout);
    CAPTURE(event_name);
    CAPTURE(stderr_text_);
    REQUIRE(line.has_value());
    if (!line.has_value()) return "{}";
    return *line;
  }

  [[nodiscard]] std::string WaitPatch(
      std::string_view kind, std::vector<std::string>* skipped = nullptr,
      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    auto line = ReadUntil(
        [kind](pike::json::View root) {
          if (root.GetString("type") != "event" ||
              root.GetString("event") != "patch") {
            return false;
          }
          const auto p = root.Find("patch");
          return p.IsObject() && p.GetString("kind") == kind;
        },
        skipped, timeout);
    CAPTURE(kind);
    CAPTURE(stderr_text_);
    REQUIRE(line.has_value());
    if (!line.has_value()) return "{}";
    return *line;
  }

  [[nodiscard]] std::string WaitHostRequest(
      std::string_view kind, std::vector<std::string>* skipped = nullptr,
      std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
    auto line = ReadUntil(
        [kind](pike::json::View root) {
          return root.GetString("type") == "host_request" &&
                 root.GetString("kind") == kind;
        },
        skipped, timeout);
    CAPTURE(kind);
    CAPTURE(stderr_text_);
    REQUIRE(line.has_value());
    if (!line.has_value()) return "{}";
    return *line;
  }

  [[nodiscard]] std::optional<pike::ProcDriver::Outcome> WaitForExit(
      std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
    if (!has_proc_) return proc_outcome_;
    const auto deadline = pike::EventLoop::Now() + timeout;
    while (!proc_outcome_.has_value()) {
      wait_op_ = loop_.CreateOp();
      const auto st = loop_.RunUntil(wait_op_, deadline);
      wait_op_ = 0U;
      if (!st.has_value()) break;
    }
    return proc_outcome_;
  }

  [[nodiscard]] const std::vector<RecordedHostFrame>& Transcript()
      const noexcept {
    return transcript_;
  }
  [[nodiscard]] const std::string& Stderr() const noexcept {
    return stderr_text_;
  }
  [[nodiscard]] const std::string& LastError() const noexcept {
    return last_error_;
  }

 private:
  void CompleteWaiter() {
    if (wait_op_ != 0U) {
      loop_.Complete(wait_op_);
    }
  }

  void FlushProcStdin() {
    if (!has_proc_ || proc_op_ == 0U) return;
    if (!stdin_pending_.empty()) {
      const auto written = procs_.WriteStdin(proc_op_, stdin_pending_);
      if (!written.has_value()) {
        stdin_pending_.clear();
        return;
      }
      stdin_pending_.erase(0, *written);
      if (!stdin_pending_.empty()) {
        (void)procs_.SetStdinWritableCallback(
            proc_op_, [this](pike::OpId) { FlushProcStdin(); });
        return;
      }
    }
    if (close_stdin_after_flush_) {
      close_stdin_after_flush_ = false;
      (void)procs_.CloseStdin(proc_op_);
    }
  }

  void PushInboundLine(std::string_view line) {
    inbox_.emplace_back(line);
    transcript_.push_back({.dir = "s2c", .line = std::string{line}});
    CompleteWaiter();
  }

  void OnStdoutChunk(std::string_view chunk) {
    (void)stdout_framer_.Feed(
        chunk, [this](std::string_view line) { PushInboundLine(line); });
  }

  void FlushUnixWrite() {
    if (!sock_fd_.Valid()) return;
    if (sock_framer_.HasPendingWrite()) {
      const auto res = sock_framer_.FlushToFd(sock_fd_.Get());
      if (!res.has_value()) {
        eof_ = true;
        CompleteWaiter();
        return;
      }
    }
    if (sock_registered_) {
      const std::uint32_t want =
          EPOLLIN | EPOLLRDHUP |
          (sock_framer_.HasPendingWrite() ? EPOLLOUT : 0U);
      (void)loop_.ModifyFd(sock_fd_.Get(), want);
    }
  }

  void OnUnixEvents(std::uint32_t events) {
    if ((events & EPOLLOUT) != 0U) {
      FlushUnixWrite();
    }
    if ((events & EPOLLIN) != 0U && sock_fd_.Valid()) {
      std::array<char, 8192> buf{};
      for (;;) {
        const ssize_t n = ::read(sock_fd_.Get(), buf.data(), buf.size());
        if (n > 0) {
          (void)sock_framer_.Feed(
              std::string_view{buf.data(), static_cast<std::size_t>(n)},
              [this](std::string_view line) { PushInboundLine(line); });
          continue;
        }
        if (n == 0) {
          eof_ = true;
          CompleteWaiter();
          break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        eof_ = true;
        CompleteWaiter();
        break;
      }
    }
    if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U) {
      eof_ = true;
      CompleteWaiter();
    }
  }

  pike::EventLoop& loop_;
  pike::ProcDriver procs_;
  bool has_proc_{false};
  pike::OpId proc_op_{0U};
  std::string stdin_pending_{};
  bool close_stdin_after_flush_{false};
  std::optional<pike::ProcDriver::Outcome> proc_outcome_{};
  pike::UniqueFd sock_fd_{};
  bool sock_registered_{false};
  pike::PipeFramer stdout_framer_{pike::PipeFramerLimits{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  pike::PipeFramer sock_framer_{pike::PipeFramerLimits{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  std::deque<std::string> inbox_{};
  // Every frame; the last `inbox_.size()` entries are the unread ones.
  std::vector<RecordedHostFrame> transcript_{};
  std::string stderr_text_{};
  std::string last_error_{};
  bool eof_{false};
  pike::OpId wait_op_{0U};
};

}  // namespace pike::test
