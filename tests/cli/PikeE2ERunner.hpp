#pragma once

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace pike::test {

struct RunResult {
  int exit_code{-1};
  std::string stdout_text{};
  std::string stderr_text{};
};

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

inline std::string AutoSessionDbPath() {
  static std::atomic<unsigned> counter{0};
  return "/tmp/pike-e2e-session-" + std::to_string(::getpid()) + "-" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) +
         ".db";
}

// Spawns the real pike binary with an exact environment (no inheritance).
// When `cwd` is non-empty the child chdirs into it before exec. `stdin_text`
// is fed through a pipe (empty means immediate EOF), so every run has a
// deterministic non-TTY stdin. Unless the caller provides PIKE_SESSION_DB,
// each run gets an isolated temporary journal that is removed afterwards.
inline RunResult RunPike(const std::vector<std::string>& args,
                         const std::vector<std::string>& env,
                         const std::string& cwd = {},
                         std::string_view stdin_text = {}) {
  int out_pipe[2];
  int err_pipe[2];
  int in_pipe[2];
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0 ||
      ::pipe(in_pipe) != 0) {
    return {.exit_code = -1};
  }

  bool has_session_db = false;
  for (const std::string& entry : env) {
    if (entry.starts_with("PIKE_SESSION_DB=")) {
      has_session_db = true;
      break;
    }
  }
  std::vector<std::string> child_env = env;
  std::string auto_db;
  if (!has_session_db) {
    auto_db = AutoSessionDbPath();
    child_env.push_back("PIKE_SESSION_DB=" + auto_db);
  }

  const pid_t pid = ::fork();
  if (pid == 0) {
    if (!cwd.empty()) {
      ::chdir(cwd.c_str());
    }
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);

    std::vector<std::string> argv_storage;
    argv_storage.push_back(PIKE_E2E_PIKE_BIN);
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<char*> envp;
    envp.reserve(child_env.size() + 1);
    for (auto& s : child_env) {
      // Strings outlive execve (copied by the kernel at exec); discarding
      // const here only satisfies the legacy char* const envp[] signature.
      envp.push_back(const_cast<char*>(s.data()));
    }
    envp.push_back(nullptr);

    ::execve(PIKE_E2E_PIKE_BIN, argv.data(), envp.data());
    _exit(127);
  }

  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  ::close(in_pipe[0]);
  std::size_t written = 0;
  while (written < stdin_text.size()) {
    const ssize_t chunk =
        ::write(in_pipe[1], stdin_text.data() + written,
                stdin_text.size() - written);
    if (chunk < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    written += static_cast<std::size_t>(chunk);
  }
  ::close(in_pipe[1]);
  RunResult result;
  result.stdout_text = ReadAll(out_pipe[0]);
  result.stderr_text = ReadAll(err_pipe[0]);
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);

  int status = 0;
  if (::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  }
  if (!auto_db.empty()) {
    std::remove(auto_db.c_str());
    std::remove((auto_db + "-wal").c_str());
    std::remove((auto_db + "-shm").c_str());
  }
  return result;
}

}  // namespace pike::test
