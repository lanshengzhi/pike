#pragma once

#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <span>
#include <string>
#include <string_view>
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
  const auto it = std::ranges::find_if(docs, [&](const json::Value& doc) {
    return IsRpcResponseWithId(doc, id);
  });
  return it != docs.end() ? &*it : nullptr;
}

// Bidirectional pipe harness for interactive `--mode rpc` E2E tests.
class RpcClient {
 public:
  RpcClient(const std::vector<std::string>& args,
            const std::vector<std::string>& env, const std::string& cwd) {
    int in_fds[2]{-1, -1}, out_fds[2]{-1, -1}, err_fds[2]{-1, -1};
    REQUIRE(::pipe(in_fds) == 0);
    UniqueFd in_r(in_fds[0]), in_w(in_fds[1]);
    REQUIRE(::pipe(out_fds) == 0);
    UniqueFd out_r(out_fds[0]), out_w(out_fds[1]);
    REQUIRE(::pipe(err_fds) == 0);
    UniqueFd err_r(err_fds[0]), err_w(err_fds[1]);

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      (void)::dup2(in_r.Get(), STDIN_FILENO);
      (void)::dup2(out_w.Get(), STDOUT_FILENO);
      (void)::dup2(err_w.Get(), STDERR_FILENO);
      in_r.Reset();
      in_w.Reset();
      out_r.Reset();
      out_w.Reset();
      err_r.Reset();
      err_w.Reset();
      std::vector<std::string> env_storage = env;
      if (std::ranges::none_of(env_storage, [](const std::string& e) {
            return e.starts_with("PATH=");
          })) {
        if (const char* path = std::getenv("PATH"); path != nullptr) {
          env_storage.push_back(std::string{"PATH="} + path);
        }
      }
      ExecPike(args, env_storage, cwd);
    }
    pid_ = pid;
    stdin_fd_ = std::move(in_w);
    stdout_fd_ = std::move(out_r);
    stderr_fd_ = std::move(err_r);
  }

  ~RpcClient() {
    if (pid_ > 0) {
      stdin_fd_.Reset();
      (void)::kill(pid_, SIGKILL);
      int status = 0;
      (void)::waitpid(pid_, &status, 0);
    }
  }

  RpcClient(const RpcClient&) = delete;
  RpcClient& operator=(const RpcClient&) = delete;

  void SendLine(std::string_view line) {
    REQUIRE(stdin_fd_.Valid());
    std::string payload{line};
    payload.push_back('\n');
    for (std::size_t off = 0; off < payload.size();) {
      const ssize_t n =
          ::write(stdin_fd_.Get(), payload.data() + off, payload.size() - off);
      if (n < 0 && errno == EINTR) continue;
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }

  void SendLines(std::initializer_list<std::string_view> lines) {
    for (std::string_view line : lines) SendLine(line);
  }

  std::optional<std::string> ReadNextLine(int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      if (const auto nl = stdout_buf_.find('\n'); nl != std::string::npos) {
        std::string line = stdout_buf_.substr(0, nl);
        stdout_buf_.erase(0, nl + 1);
        if (!line.empty()) return line;
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) return std::nullopt;
      pollfd pfd{.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      const int pr = ::poll(&pfd, 1, rem);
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
    auto line = ReadNextLine(timeout_ms);
    return line.has_value() ? std::optional<json::Value>{ParseJson(*line)}
                            : std::nullopt;
  }

  std::vector<json::Value> ReadUntil(
      const std::function<bool(const json::Value&)>& pred,
      int timeout_ms = 5000) {
    std::vector<json::Value> collected;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now())
              .count());
      if (rem <= 0) break;
      auto doc = ReadNextJson(rem);
      if (!doc.has_value()) break;
      const bool done = pred(*doc);
      collected.push_back(std::move(*doc));
      if (done) break;
    }
    return collected;
  }

  std::vector<json::Value> ReadThroughId(std::string_view id,
                                         int timeout_ms = 5000) {
    auto events = ReadUntil(
        [&](const json::Value& e) { return IsRpcResponseWithId(e, id); },
        timeout_ms);
    REQUIRE_FALSE(events.empty());
    REQUIRE(IsRpcResponseWithId(events.back(), id));
    return events;
  }

  std::vector<json::Value> ReadUntilType(std::string_view type,
                                         int timeout_ms = 5000) {
    auto events = ReadUntil(
        [&](const json::Value& e) { return e.GetString("type") == type; },
        timeout_ms);
    REQUIRE_FALSE(events.empty());
    REQUIRE(events.back().GetString("type") == type);
    return events;
  }

  json::Value Request(std::string_view line, std::string_view id,
                      int timeout_ms = 5000) {
    SendLine(line);
    auto events = ReadThroughId(id, timeout_ms);
    return std::move(events.back());
  }

  std::pair<int, std::string> CloseStdinAndWait() {
    stdin_fd_.Reset();
    std::string stderr_text;
    bool out_open = stdout_fd_.Valid();
    bool err_open = stderr_fd_.Valid();
    char buf[4096];
    while (out_open || err_open) {
      pollfd pfds[2]{};
      nfds_t nfds = 0;
      int out_idx = -1, err_idx = -1;
      if (out_open) {
        out_idx = static_cast<int>(nfds);
        pfds[nfds++] = {.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      if (err_open) {
        err_idx = static_cast<int>(nfds);
        pfds[nfds++] = {.fd = stderr_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      const int pr = ::poll(pfds, nfds, 5000);
      if (pr < 0 && errno == EINTR) continue;
      if (pr <= 0) break;
      if (out_idx >= 0 && pfds[out_idx].revents != 0) {
        const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
          out_open = false;
        }
      }
      if (err_idx >= 0 && pfds[err_idx].revents != 0) {
        const ssize_t n = ::read(stderr_fd_.Get(), buf, sizeof(buf));
        if (n > 0) {
          stderr_text.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
          err_open = false;
        }
      }
    }
    int status = 0;
    while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1,
            std::move(stderr_text)};
  }

  void CloseCleanly(bool require_empty_stderr = true) {
    const auto [code, err] = CloseStdinAndWait();
    INFO("stderr=" << err);
    CHECK(code == 0);
    if (require_empty_stderr) CHECK(err.empty());
  }

 private:
  pid_t pid_{-1};
  UniqueFd stdin_fd_{};
  UniqueFd stdout_fd_{};
  UniqueFd stderr_fd_{};
  std::string stdout_buf_{};
};

}  // namespace pike::test
