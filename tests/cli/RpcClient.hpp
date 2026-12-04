#pragma once

#include "JsonTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::test {

// Bidirectional pipe harness for interactive `--mode rpc` E2E tests.
class RpcClient {
 public:
  RpcClient(const std::vector<std::string>& args,
            const std::vector<std::string>& env, const std::string& cwd) {
    int in_fds[2]{-1, -1};
    int out_fds[2]{-1, -1};
    int err_fds[2]{-1, -1};
    REQUIRE(::pipe(in_fds) == 0);
    pike::UniqueFd in_read(in_fds[0]);
    pike::UniqueFd in_write(in_fds[1]);
    REQUIRE(::pipe(out_fds) == 0);
    pike::UniqueFd out_read(out_fds[0]);
    pike::UniqueFd out_write(out_fds[1]);
    REQUIRE(::pipe(err_fds) == 0);
    pike::UniqueFd err_read(err_fds[0]);
    pike::UniqueFd err_write(err_fds[1]);

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      (void)::dup2(in_read.Get(), STDIN_FILENO);
      (void)::dup2(out_write.Get(), STDOUT_FILENO);
      (void)::dup2(err_write.Get(), STDERR_FILENO);
      in_read.Reset();
      in_write.Reset();
      out_read.Reset();
      out_write.Reset();
      err_read.Reset();
      err_write.Reset();

      std::vector<std::string> env_storage = env;
      bool has_path = false;
      for (const std::string& e : env_storage) {
        if (e.starts_with("PATH=")) {
          has_path = true;
          break;
        }
      }
      if (!has_path) {
        if (const char* path = std::getenv("PATH"); path != nullptr) {
          env_storage.push_back(std::string{"PATH="} + path);
        }
      }
      ExecPike(args, env_storage, cwd);
    }

    pid_ = pid;
    stdin_fd_ = std::move(in_write);
    stdout_fd_ = std::move(out_read);
    stderr_fd_ = std::move(err_read);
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
    std::size_t off = 0;
    while (off < payload.size()) {
      const ssize_t n =
          ::write(stdin_fd_.Get(), payload.data() + off, payload.size() - off);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }

  std::optional<std::string> ReadNextLine(int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      if (const auto nl = stdout_buf_.find('\n'); nl != std::string::npos) {
        std::string line = stdout_buf_.substr(0, nl);
        stdout_buf_.erase(0, nl + 1);
        if (line.empty()) {
          continue;
        }
        return line;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return std::nullopt;
      }
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      pollfd pfd{};
      pfd.fd = stdout_fd_.Get();
      pfd.events = POLLIN;
      const int pr = ::poll(&pfd, 1, static_cast<int>(remaining.count()));
      if (pr < 0 && errno == EINTR) {
        continue;
      }
      if (pr <= 0) {
        return std::nullopt;
      }
      char buf[4096];
      const ssize_t n = ::read(stdout_fd_.Get(), buf, sizeof(buf));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return std::nullopt;
      }
      stdout_buf_.append(buf, static_cast<std::size_t>(n));
    }
  }

  std::optional<pike::json::Value> ReadNextJson(int timeout_ms = 5000) {
    auto line = ReadNextLine(timeout_ms);
    if (!line.has_value()) {
      return std::nullopt;
    }
    return ParseJson(*line);
  }

  std::vector<pike::json::Value> ReadUntil(
      const std::function<bool(const pike::json::Value&)>& pred,
      int timeout_ms = 5000) {
    std::vector<pike::json::Value> collected;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (true) {
      const auto now = std::chrono::steady_clock::now();
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      if (rem <= 0) {
        break;
      }
      auto doc = ReadNextJson(rem);
      if (!doc.has_value()) {
        break;
      }
      const bool done = pred(*doc);
      collected.push_back(std::move(*doc));
      if (done) {
        break;
      }
    }
    return collected;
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
      int out_idx = -1;
      int err_idx = -1;
      if (out_open) {
        out_idx = static_cast<int>(nfds);
        pfds[nfds++] =
            pollfd{.fd = stdout_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      if (err_open) {
        err_idx = static_cast<int>(nfds);
        pfds[nfds++] =
            pollfd{.fd = stderr_fd_.Get(), .events = POLLIN, .revents = 0};
      }
      const int pr = ::poll(pfds, nfds, 5000);
      if (pr < 0 && errno == EINTR) {
        continue;
      }
      if (pr <= 0) {
        break;
      }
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
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return {code, std::move(stderr_text)};
  }

 private:
  pid_t pid_{-1};
  pike::UniqueFd stdin_fd_{};
  pike::UniqueFd stdout_fd_{};
  pike::UniqueFd stderr_fd_{};
  std::string stdout_buf_{};
};

}  // namespace pike::test
