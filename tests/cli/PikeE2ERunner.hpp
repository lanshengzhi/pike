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
  std::string stdout_text{}, stderr_text{};
};

struct E2eWorkspace {
  TempDir workspace, scripts, captures, sessions;
};

[[noreturn]] inline void ExecPike(const std::vector<std::string>& args,
                                  const std::vector<std::string>& env,
                                  const std::string& cwd) {
  if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(127);
  std::vector<std::string> storage{PikeBin()};
  storage.insert(storage.end(), args.begin(), args.end());
  std::vector<char*> argv, envp;
  argv.reserve(storage.size() + 1);
  for (auto& a : storage) argv.push_back(a.data());
  argv.push_back(nullptr);
  envp.reserve(env.size() + 1);
  for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
  envp.push_back(nullptr);
  ::execve(PikeBin(), argv.data(), envp.data());
  ::_exit(127);
}

inline std::string ReadAll(int fd) {
  std::string out;
  char buf[4096];
  for (ssize_t n = 0; (n = ::read(fd, buf, sizeof(buf))) > 0;)
    out.append(buf, static_cast<std::size_t>(n));
  return out;
}

struct RunStreamOptions {
  std::string cwd{}, stdin_text{};
  bool stdin_tty{false}, stdout_tty{false};
};

inline RunResult RunPikeWithStreams(const std::vector<std::string>& args,
                                    const std::vector<std::string>& env,
                                    const RunStreamOptions& opts) {
  auto open_pair = [](bool tty, bool raw, UniqueFd& a, UniqueFd& b) {
    int fds[2]{-1, -1};
    if (tty) {
      if (::openpty(&fds[0], &fds[1], nullptr, nullptr, nullptr) != 0)
        return false;
      if (raw) {
        termios t{};
        if (::tcgetattr(fds[1], &t) == 0) {
          t.c_oflag &= ~static_cast<tcflag_t>(OPOST);
          (void)::tcsetattr(fds[1], TCSANOW, &t);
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
  if (!open_pair(opts.stdin_tty, false, in_a, in_b) ||
      !open_pair(opts.stdout_tty, true, out_a, out_b) ||
      !open_pair(false, false, err_r, err_w))
    return {};

  const bool has_sdir =
      std::ranges::any_of(env,
                          [](const std::string& e) {
                            return e.starts_with("PIKE_SESSION_DIR=") ||
                                   e.starts_with("PIKE_DATA_DIR=") ||
                                   e.starts_with("PIKE_AGENT_DIR=");
                          }) ||
      std::ranges::any_of(args, [](const std::string& a) {
        return a == "--agent-dir" || a.starts_with("--agent-dir=");
      });
  std::vector<std::string> cenv = env;
  std::string auto_dir;
  if (!has_sdir) {
    static std::atomic<unsigned> seq{0};
    auto_dir = "/tmp/pike-e2e-sessions-" + std::to_string(::getpid()) + "-" +
               std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    cenv.push_back("PIKE_SESSION_DIR=" + auto_dir);
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(opts.stdin_tty ? in_b.Get() : in_a.Get(), STDIN_FILENO);
    ::dup2(out_b.Get(), STDOUT_FILENO);
    ::dup2(err_w.Get(), STDERR_FILENO);
    for (auto* f : {&in_a, &in_b, &out_a, &out_b, &err_r, &err_w}) f->Reset();
    ExecPike(args, cenv, opts.cwd);
  }
  if (opts.stdin_tty) {
    in_b.Reset();
  } else {
    in_a.Reset();
    for (std::size_t off = 0; off < opts.stdin_text.size();) {
      const ssize_t n = ::write(in_b.Get(), opts.stdin_text.data() + off,
                                opts.stdin_text.size() - off);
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
  RunResult r{.stdout_text = ReadAll(out_a.Get()),
              .stderr_text = ReadAll(err_r.Get())};
  out_a.Reset();
  err_r.Reset();
  int st = 0;
  if (::waitpid(pid, &st, 0) == pid && WIFEXITED(st))
    r.exit_code = WEXITSTATUS(st);
  in_a.Reset();
  if (!auto_dir.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(auto_dir, ec);
  }
  return r;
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
  ProcDriver drv{loop};
  std::vector<std::string> argv{PikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  ProcDriver::SpawnConfig cfg{
      .stdin_pipe = !stdin_text.empty(),
      .deadline = EventLoop::Now() + std::chrono::seconds{10},
      .working_directory = cwd,
      .env_unset = {"ANTHROPIC_API_KEY", "OPENAI_API_KEY", "GEMINI_API_KEY",
                    "GOOGLE_API_KEY", "OPENROUTER_API_KEY", "PIKE_PROVIDER",
                    "PIKE_MODEL", "PIKE_OFFLINE", "PIKE_MCP_CONFIG",
                    "ALL_PROXY", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy",
                    "http_proxy", "https_proxy"},
  };
  for (const auto& e : env)
    if (const auto eq = e.find('='); eq != std::string::npos)
      cfg.env_set.emplace_back(e.substr(0, eq), e.substr(eq + 1));
  auto o = RunCmd(loop, drv, std::move(argv), std::move(cfg), stdin_text);
  return {o.exit_code, std::move(o.stdout_data), std::move(o.stderr_data)};
}

}  // namespace pike::test
