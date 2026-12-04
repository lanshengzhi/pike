#pragma once

#include "ProcTestHelpers.hpp"
#include "TestUtils.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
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
  if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
    ::_exit(127);
  }
  std::vector<std::string> argv_storage{pike::test::PikeBin()};
  argv_storage.insert(argv_storage.end(), args.begin(), args.end());
  std::vector<char*> argv;
  argv.reserve(argv_storage.size() + 1);
  for (auto& value : argv_storage) {
    argv.push_back(value.data());
  }
  argv.push_back(nullptr);

  std::vector<char*> envp;
  envp.reserve(env.size() + 1);
  for (const auto& value : env) {
    envp.push_back(const_cast<char*>(value.c_str()));
  }
  envp.push_back(nullptr);
  ::execve(pike::test::PikeBin(), argv.data(), envp.data());
  ::_exit(127);
}

inline std::string ReadAll(int fd) {
  std::string out;
  char buf[4096];
  while (const ssize_t n = ::read(fd, buf, sizeof(buf))) {
    if (n < 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  return out;
}

inline std::string AutoSessionDirPath() {
  static std::atomic<unsigned> counter{0};
  return "/tmp/pike-e2e-sessions-" + std::to_string(::getpid()) + "-" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

// Selects which child streams are attached to a pseudo terminal. The default
// (both false) keeps stdin/stdout as pipes, which is the ordinary non-TTY
// script shape. A TTY stdout is configured without output post-processing so
// captured text keeps plain '\n' line endings while isatty(STDOUT_FILENO)
// still reports true. TTY stdin is never fed input: the process under test
// must decide not to read it.
struct RunStreamOptions {
  std::string cwd{};
  std::string stdin_text{};
  bool stdin_tty{false};
  bool stdout_tty{false};
};

// Spawns the real pike binary with an exact environment (no inheritance).
// When `cwd` is non-empty the child chdirs into it before exec. `stdin_text`
// is fed through a pipe (empty means immediate EOF), so every default run has
// a deterministic non-TTY stdin. Unless the caller provides PIKE_SESSION_DIR or
// PIKE_DATA_DIR, each run gets an isolated temporary session directory that is
// removed afterwards.
inline RunResult RunPikeWithStreams(const std::vector<std::string>& args,
                                    const std::vector<std::string>& env,
                                    const RunStreamOptions& options) {
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  int in_pipe[2]{-1, -1};
  int stdin_master{-1};
  int stdin_slave{-1};
  int stdout_master{-1};
  int stdout_slave{-1};

  if (options.stdin_tty) {
    if (::openpty(&stdin_master, &stdin_slave, nullptr, nullptr, nullptr) !=
        0) {
      return {.exit_code = -1};
    }
  } else if (::pipe(in_pipe) != 0) {
    return {.exit_code = -1};
  }

  if (options.stdout_tty) {
    if (::openpty(&stdout_master, &stdout_slave, nullptr, nullptr, nullptr) !=
        0) {
      return {.exit_code = -1};
    }
    termios attributes{};
    if (::tcgetattr(stdout_slave, &attributes) == 0) {
      attributes.c_oflag &= ~static_cast<tcflag_t>(OPOST);
      (void)::tcsetattr(stdout_slave, TCSANOW, &attributes);
    }
  } else if (::pipe(out_pipe) != 0) {
    return {.exit_code = -1};
  }

  if (::pipe(err_pipe) != 0) {
    return {.exit_code = -1};
  }

  bool has_session_dir = false;
  for (const std::string& entry : env) {
    if (entry.starts_with("PIKE_SESSION_DIR=") ||
        entry.starts_with("PIKE_DATA_DIR=") ||
        entry.starts_with("PIKE_AGENT_DIR=")) {
      has_session_dir = true;
      break;
    }
  }
  if (!has_session_dir) {
    for (const std::string& arg : args) {
      if (arg == "--agent-dir" || arg.starts_with("--agent-dir=")) {
        has_session_dir = true;
        break;
      }
    }
  }
  std::vector<std::string> child_env = env;
  std::string auto_session_dir;
  if (!has_session_dir) {
    auto_session_dir = AutoSessionDirPath();
    child_env.push_back("PIKE_SESSION_DIR=" + auto_session_dir);
  }

  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(options.stdin_tty ? stdin_slave : in_pipe[0], STDIN_FILENO);
    ::dup2(options.stdout_tty ? stdout_slave : out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    for (const int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1],
                         err_pipe[0], err_pipe[1], stdin_master, stdin_slave,
                         stdout_master, stdout_slave}) {
      if (fd >= 0) {
        ::close(fd);
      }
    }

    ExecPike(args, child_env, options.cwd);
  }

  if (options.stdin_tty) {
    ::close(stdin_slave);
    stdin_slave = -1;
  } else {
    ::close(in_pipe[0]);
    in_pipe[0] = -1;
    std::size_t written = 0;
    while (written < options.stdin_text.size()) {
      const ssize_t chunk =
          ::write(in_pipe[1], options.stdin_text.data() + written,
                  options.stdin_text.size() - written);
      if (chunk < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      written += static_cast<std::size_t>(chunk);
    }
    ::close(in_pipe[1]);
    in_pipe[1] = -1;
  }

  if (options.stdout_tty) {
    ::close(stdout_slave);
    stdout_slave = -1;
  } else {
    ::close(out_pipe[1]);
    out_pipe[1] = -1;
  }
  ::close(err_pipe[1]);
  err_pipe[1] = -1;

  RunResult result;
  result.stdout_text =
      ReadAll(options.stdout_tty ? stdout_master : out_pipe[0]);
  result.stderr_text = ReadAll(err_pipe[0]);
  if (out_pipe[0] >= 0) {
    ::close(out_pipe[0]);
    out_pipe[0] = -1;
  }
  if (stdout_master >= 0) {
    ::close(stdout_master);
    stdout_master = -1;
  }
  ::close(err_pipe[0]);
  err_pipe[0] = -1;

  int status = 0;
  if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  }
  if (stdin_master >= 0) {
    ::close(stdin_master);
    stdin_master = -1;
  }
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
      args, env,
      RunStreamOptions{.cwd = cwd, .stdin_text = std::string{stdin_text}});
}

inline RunResult RunPikeOnLoop(EventLoop& loop,
                               const std::vector<std::string>& args,
                               const std::vector<std::string>& env,
                               const std::string& cwd,
                               std::string_view stdin_text = {}) {
  ProcDriver driver{loop};
  std::vector<std::string> argv{pike::test::PikeBin()};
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
