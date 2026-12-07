#pragma once

#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::test {

inline bool IsRpcResponseWithId(const json::Value& doc, std::string_view id) {
  return doc.GetString("type") == "response" && doc.GetString("id") == id;
}

inline const json::Value* FindRpcResponse(std::span<const json::Value> docs,
                                          std::string_view id) {
  const auto it = std::ranges::find_if(
      docs, [&](const auto& d) { return IsRpcResponseWithId(d, id); });
  return it != docs.end() ? &*it : nullptr;
}

class RpcClient {
 public:
  RpcClient(const std::vector<std::string>& args,
            const std::vector<std::string>& env, const std::string& cwd,
            EventLoop* loop = nullptr)
      : loop_(loop) {
    int in_f[2]{-1, -1}, out_f[2]{-1, -1}, err_f[2]{-1, -1};
    REQUIRE(::pipe(in_f) == 0);
    REQUIRE(::pipe(out_f) == 0);
    REQUIRE(::pipe(err_f) == 0);
    UniqueFd in_r(in_f[0]), in_w(in_f[1]), out_r(out_f[0]), out_w(out_f[1]),
        err_r(err_f[0]), err_w(err_f[1]);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      (void)::dup2(in_r.Get(), STDIN_FILENO);
      (void)::dup2(out_w.Get(), STDOUT_FILENO);
      (void)::dup2(err_w.Get(), STDERR_FILENO);
      for (auto* f : {&in_r, &in_w, &out_r, &out_w, &err_r, &err_w}) f->Reset();
      std::vector<std::string> cenv = env;
      if (std::ranges::none_of(
              cenv, [](const auto& e) { return e.starts_with("PATH="); }))
        if (const char* p = std::getenv("PATH"))
          cenv.push_back(std::string{"PATH="} + p);
      ExecPike(args, cenv, cwd);
    }
    pid_ = pid;
    stdin_fd_ = std::move(in_w);
    stdout_fd_ = std::move(out_r);
    stderr_fd_ = std::move(err_r);
    if (loop_ != nullptr) {
      for (int fd : {stdout_fd_.Get(), stderr_fd_.Get()}) {
        const int fl = ::fcntl(fd, F_GETFL, 0);
        REQUIRE(fl >= 0);
        REQUIRE(::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
      }
    }
  }

  ~RpcClient() {
    if (pid_ > 0) {
      stdin_fd_.Reset();
      (void)::kill(pid_, SIGKILL);
      int st = 0;
      (void)::waitpid(pid_, &st, 0);
    }
  }
  RpcClient(const RpcClient&) = delete;
  RpcClient& operator=(const RpcClient&) = delete;

  void SendLine(std::string_view line) {
    REQUIRE(stdin_fd_.Valid());
    std::string p{line};
    p.push_back('\n');
    for (std::size_t off = 0; off < p.size();) {
      const ssize_t n =
          ::write(stdin_fd_.Get(), p.data() + off, p.size() - off);
      if (n < 0 && errno == EINTR) continue;
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }
  void SendLines(std::initializer_list<std::string_view> lines) {
    for (std::string_view l : lines) SendLine(l);
  }
  void SendRaw(std::string_view bytes) {
    REQUIRE(stdin_fd_.Valid());
    for (std::size_t off = 0; off < bytes.size();) {
      const ssize_t n =
          ::write(stdin_fd_.Get(), bytes.data() + off, bytes.size() - off);
      if (n < 0 && errno == EINTR) continue;
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }
  void CloseStdin() noexcept { stdin_fd_.Reset(); }
  void SendSignal(int sig) noexcept {
    if (pid_ > 0) (void)::kill(pid_, sig);
  }

  std::optional<std::string> ReadNextLine(int timeout_ms = 5000) {
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    if (loop_ != nullptr) {
      auto take_line = [&]() -> std::optional<std::string> {
        while (true) {
          const auto nl = stdout_buf_.find('\n');
          if (nl == std::string::npos) return std::nullopt;
          std::string line = stdout_buf_.substr(0, nl);
          stdout_buf_.erase(0, nl + 1);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          if (!line.empty()) return line;
        }
      };
      if (auto cached = take_line()) return cached;
      if (!stdout_fd_.Valid()) return std::nullopt;
      std::optional<std::string> out;
      const OpId done = loop_->CreateOp();
      const auto reg = loop_->RegisterFd(
          stdout_fd_.Get(), EPOLLIN | EPOLLHUP | EPOLLERR, [&](std::uint32_t) {
            char buf[8192];
            for (;;) {
              const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
              if (n > 0) {
                stdout_buf_.append(buf, static_cast<std::size_t>(n));
                if (!out.has_value()) {
                  out = take_line();
                  if (out.has_value()) {
                    loop_->Complete(done);
                    return;
                  }
                }
                continue;
              }
              if (n == 0) {
                if (!out.has_value()) out = take_line();
                loop_->Complete(done);
                return;
              }
              if (errno == EINTR) continue;
              if (errno == EAGAIN || errno == EWOULDBLOCK) return;
              loop_->Complete(done);
              return;
            }
          });
      REQUIRE(reg.has_value());
      (void)loop_->RunUntil(done, dl);
      (void)loop_->RemoveFd(stdout_fd_.Get());
      return out;
    }
    while (true) {
      if (const auto nl = stdout_buf_.find('\n'); nl != std::string::npos) {
        std::string line = stdout_buf_.substr(0, nl);
        stdout_buf_.erase(0, nl + 1);
        if (!line.empty()) return line;
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= dl) return std::nullopt;
      pollfd pfd{.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      const int pr = ::poll(
          &pfd, 1,
          static_cast<int>(
              std::chrono::duration_cast<std::chrono::milliseconds>(dl - now)
                  .count()));
      if (pr < 0 && errno == EINTR) continue;
      if (pr <= 0) return std::nullopt;
      char buf[4096];
      const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return std::nullopt;
      stdout_buf_.append(buf, static_cast<std::size_t>(n));
    }
  }

  std::optional<json::Value> ReadNextJson(int timeout_ms = 5000) {
    auto l = ReadNextLine(timeout_ms);
    return l ? std::optional<json::Value>{ParseJson(*l)} : std::nullopt;
  }

  std::vector<json::Value> ReadUntil(
      const std::function<bool(const json::Value&)>& pred,
      int timeout_ms = 5000) {
    std::vector<json::Value> out;
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (true) {
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              dl - std::chrono::steady_clock::now())
              .count());
      if (rem <= 0) break;
      auto d = ReadNextJson(rem);
      if (!d) break;
      const bool done = pred(*d);
      out.push_back(std::move(*d));
      if (done) break;
    }
    return out;
  }

  std::vector<json::Value> ReadThroughId(std::string_view id,
                                         int timeout_ms = 5000) {
    auto ev = ReadUntil(
        [&](const auto& e) { return IsRpcResponseWithId(e, id); }, timeout_ms);
    REQUIRE_FALSE(ev.empty());
    REQUIRE(IsRpcResponseWithId(ev.back(), id));
    return ev;
  }
  std::vector<json::Value> ReadUntilType(std::string_view type,
                                         int timeout_ms = 5000) {
    auto ev = ReadUntil(
        [&](const auto& e) { return e.GetString("type") == type; }, timeout_ms);
    REQUIRE_FALSE(ev.empty());
    REQUIRE(ev.back().GetString("type") == type);
    return ev;
  }
  json::Value Request(std::string_view line, std::string_view id,
                      int timeout_ms = 5000) {
    SendLine(line);
    auto ev = ReadThroughId(id, timeout_ms);
    return std::move(ev.back());
  }

  std::pair<int, std::string> WaitForExit(bool close_stdin = true,
                                          int timeout_ms = 5000) {
    if (close_stdin) stdin_fd_.Reset();
    std::string err;
    bool out_open = stdout_fd_.Valid(), err_open = stderr_fd_.Valid();
    char buf[4096];
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while ((out_open || err_open) && std::chrono::steady_clock::now() < dl) {
      if (loop_ != nullptr) {
        (void)PumpLoopFor(*loop_, std::chrono::milliseconds{5},
                          std::chrono::milliseconds{50});
      }
      pollfd pfds[2]{};
      nfds_t nf = 0;
      int oi = -1, ei = -1;
      if (out_open) {
        oi = static_cast<int>(nf);
        pfds[nf++] = {.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      if (err_open) {
        ei = static_cast<int>(nf);
        pfds[nf++] = {.fd = stderr_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      const int pr = ::poll(pfds, nf, loop_ != nullptr ? 5 : 5000);
      if (pr < 0 && errno == EINTR) continue;
      if (pr < 0) break;
      if (pr == 0) {
        if (loop_ == nullptr) break;
        continue;
      }
      if (oi >= 0 && pfds[oi].revents != 0) {
        const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
          out_open = false;
      }
      if (ei >= 0 && pfds[ei].revents != 0) {
        const ssize_t n = ::read(stderr_fd_.Get(), buf, sizeof(buf));
        if (n > 0)
          err.append(buf, static_cast<std::size_t>(n));
        else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
          err_open = false;
      }
    }
    int st = 0;
    while (::waitpid(pid_, &st, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
    return {WIFEXITED(st)     ? WEXITSTATUS(st)
            : WIFSIGNALED(st) ? (128 + WTERMSIG(st))
                              : -1,
            std::move(err)};
  }

  std::pair<int, std::string> CloseStdinAndWait() {
    return WaitForExit(/*close_stdin=*/true);
  }

  void CloseCleanly(bool require_empty_stderr = true) {
    const auto [code, err] = CloseStdinAndWait();
    INFO("stderr=" << err);
    CHECK(code == 0);
    if (require_empty_stderr) CHECK(err.empty());
  }

 private:
  EventLoop* loop_{nullptr};
  pid_t pid_{-1};
  UniqueFd stdin_fd_{}, stdout_fd_{}, stderr_fd_{};
  std::string stdout_buf_{};
};

}  // namespace pike::test
