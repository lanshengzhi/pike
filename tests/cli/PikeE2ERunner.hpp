#pragma once

#include "ProcTestHelpers.hpp"
#include "TestUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <filesystem>
#include <pty.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace pike::test {

struct RunResult {
  int exit_code{-1};
  std::string stdout_text{};
  std::string stderr_text{};
};

struct E2eWorkspace {
  TempDir workspace;
  TempDir scripts;
  TempDir captures;
  TempDir sessions;
};

[[noreturn]] inline void ExecPike(const std::vector<std::string>& args,
                                  const std::vector<std::string>& env,
                                  const std::string& cwd) {
  if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(127);
  std::vector<std::string> argv_storage{PikeBin()};
  argv_storage.insert(argv_storage.end(), args.begin(), args.end());
  std::vector<char*> argv;
  argv.reserve(argv_storage.size() + 1);
  for (auto& value : argv_storage) argv.push_back(value.data());
  argv.push_back(nullptr);
  std::vector<char*> envp;
  envp.reserve(env.size() + 1);
  for (const auto& value : env)
    envp.push_back(const_cast<char*>(value.c_str()));
  envp.push_back(nullptr);
  ::execve(PikeBin(), argv.data(), envp.data());
  ::_exit(127);
}

inline std::string ReadAll(int fd) {
  std::string out;
  char buf[4096];
  while (const ssize_t n = ::read(fd, buf, sizeof(buf))) {
    if (n < 0) break;
    out.append(buf, static_cast<std::size_t>(n));
  }
  return out;
}

inline std::string AutoSessionDirPath() {
  static std::atomic<unsigned> counter{0};
  return "/tmp/pike-e2e-sessions-" + std::to_string(::getpid()) + "-" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

struct RunStreamOptions {
  std::string cwd{};
  std::string stdin_text{};
  bool stdin_tty{false};
  bool stdout_tty{false};
};

inline RunResult RunPikeWithStreams(const std::vector<std::string>& args,
                                    const std::vector<std::string>& env,
                                    const RunStreamOptions& options) {
  auto open_pair = [](bool tty, bool raw_out, UniqueFd& a, UniqueFd& b) {
    int fds[2]{-1, -1};
    if (tty) {
      if (::openpty(&fds[0], &fds[1], nullptr, nullptr, nullptr) != 0) {
        return false;
      }
      if (raw_out) {
        termios attrs{};
        if (::tcgetattr(fds[1], &attrs) == 0) {
          attrs.c_oflag &= ~static_cast<tcflag_t>(OPOST);
          (void)::tcsetattr(fds[1], TCSANOW, &attrs);
        }
      }
    } else if (::pipe(fds) != 0) {
      return false;
    }
    a.Reset(fds[0]);
    b.Reset(fds[1]);
    return true;
  };

  UniqueFd in_a, in_b, out_a, out_b, err_r, err_w;
  if (!open_pair(options.stdin_tty, false, in_a, in_b) ||
      !open_pair(options.stdout_tty, true, out_a, out_b) ||
      !open_pair(false, false, err_r, err_w)) {
    return {.exit_code = -1};
  }

  const bool has_session_dir =
      std::ranges::any_of(env,
                          [](const std::string& e) {
                            return e.starts_with("PIKE_SESSION_DIR=") ||
                                   e.starts_with("PIKE_DATA_DIR=") ||
                                   e.starts_with("PIKE_AGENT_DIR=");
                          }) ||
      std::ranges::any_of(args, [](const std::string& a) {
        return a == "--agent-dir" || a.starts_with("--agent-dir=");
      });
  std::vector<std::string> child_env = env;
  std::string auto_session_dir;
  if (!has_session_dir) {
    auto_session_dir = AutoSessionDirPath();
    child_env.push_back("PIKE_SESSION_DIR=" + auto_session_dir);
  }

  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(options.stdin_tty ? in_b.Get() : in_a.Get(), STDIN_FILENO);
    ::dup2(out_b.Get(), STDOUT_FILENO);
    ::dup2(err_w.Get(), STDERR_FILENO);
    in_a.Reset();
    in_b.Reset();
    out_a.Reset();
    out_b.Reset();
    err_r.Reset();
    err_w.Reset();
    ExecPike(args, child_env, options.cwd);
  }

  if (options.stdin_tty) {
    in_b.Reset();
  } else {
    in_a.Reset();
    for (std::size_t off = 0; off < options.stdin_text.size();) {
      const ssize_t n = ::write(in_b.Get(), options.stdin_text.data() + off,
                                options.stdin_text.size() - off);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      off += static_cast<std::size_t>(n);
    }
    in_b.Reset();
  }
  out_b.Reset();
  err_w.Reset();

  RunResult result;
  result.stdout_text = ReadAll(out_a.Get());
  result.stderr_text = ReadAll(err_r.Get());
  out_a.Reset();
  err_r.Reset();

  int status = 0;
  if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  }
  in_a.Reset();
  if (!auto_session_dir.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(auto_session_dir, ec);
  }
  return result;
}

inline RunResult RunPike(const std::vector<std::string>& args,
                         const std::vector<std::string>& env,
                         const std::string& cwd = {},
                         std::string_view stdin_text = {}) {
  return RunPikeWithStreams(
      args, env, {.cwd = cwd, .stdin_text = std::string{stdin_text}});
}

inline RunResult RunPikeOnLoop(EventLoop& loop,
                               const std::vector<std::string>& args,
                               const std::vector<std::string>& env,
                               const std::string& cwd,
                               std::string_view stdin_text = {}) {
  ProcDriver driver{loop};
  std::vector<std::string> argv{PikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  ProcDriver::SpawnConfig config;
  config.working_directory = cwd;
  config.stdin_pipe = !stdin_text.empty();
  config.env_unset = {
      "ANTHROPIC_API_KEY", "OPENAI_API_KEY",     "GEMINI_API_KEY",
      "GOOGLE_API_KEY",    "OPENROUTER_API_KEY", "PIKE_PROVIDER",
      "PIKE_MODEL",        "PIKE_OFFLINE",       "PIKE_MCP_CONFIG",
      "ALL_PROXY",         "HTTP_PROXY",         "HTTPS_PROXY",
      "all_proxy",         "http_proxy",         "https_proxy"};
  for (const auto& entry : env) {
    if (const auto eq = entry.find('='); eq != std::string::npos) {
      config.env_set.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
  }
  config.deadline = EventLoop::Now() + std::chrono::seconds{10};
  auto outcome =
      RunCmd(loop, driver, std::move(argv), std::move(config), stdin_text);
  return {.exit_code = outcome.exit_code,
          .stdout_text = std::move(outcome.stdout_data),
          .stderr_text = std::move(outcome.stderr_data)};
}

}  // namespace pike::test
