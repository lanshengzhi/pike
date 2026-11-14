#include <doctest/doctest.h>

#include <atomic>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

struct RunResult {
  int exit_code{-1};
  std::string stdout_text{};
  std::string stderr_text{};
};

std::string ReadAll(int fd) {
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

std::string AutoSessionDbPath() {
  static std::atomic<unsigned> counter{0};
  return "/tmp/pike-models-e2e-session-" + std::to_string(::getpid()) + "-" +
         std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) +
         ".db";
}

// Spawns the real pike binary with an exact environment (no inheritance).
// Unless the caller provides PIKE_SESSION_DB, an isolated temporary journal
// keeps session persistence out of the test's fake HOME.
RunResult RunPike(const std::vector<std::string>& args,
                  const std::vector<std::string>& env) {
  int out_pipe[2];
  int err_pipe[2];
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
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
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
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
      envp.push_back(const_cast<char*>(s.data()));
    }
    envp.push_back(nullptr);

    ::execve(PIKE_E2E_PIKE_BIN, argv.data(), envp.data());
    _exit(127);
  }

  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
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

std::string MakeTempDir(const char* tmpl) {
  std::string path{tmpl};
  char* dir = ::mkdtemp(path.data());
  REQUIRE(dir != nullptr);
  return dir;
}

void WriteFile(const std::string& path, const std::string& content) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  REQUIRE(fd >= 0);
  REQUIRE(::write(fd, content.data(), content.size()) ==
          static_cast<ssize_t>(content.size()));
  ::close(fd);
}

}  // namespace

TEST_CASE("Models command E2E: lists XDG-configured and env-discovered models") {
  // A legacy ~/.pi tree with a malformed decoy must never be consulted.
  const std::string home = MakeTempDir("/tmp/pike-models-e2e-home-XXXXXX");
  const std::string legacy_dir = home + "/.pi";
  REQUIRE(::mkdir(legacy_dir.c_str(), 0700) == 0);
  WriteFile(legacy_dir + "/models.json", "not json at all {{{");

  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-xdg-XXXXXX");
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(::mkdir(pike_dir.c_str(), 0700) == 0);
  WriteFile(pike_dir + "/models.json", R"json({
    "default_model": "gpt-4.1",
    "models": [
      {"id": "gpt-4.1", "base_url": "https://api.openai.com/v1",
       "api_key_env": "PIKE_E2E_KEY"},
      {"id": "local-qwen", "base_url": "http://127.0.0.1:3425/v1",
       "router": true}
    ]
  })json");

  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=" + home,
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_E2E_KEY=sk-e2e-secret",
          "PIKE_BASE_URL=http://127.0.0.1:48921/v1",
          "PIKE_API_KEY=sk-env-secret",
          "PIKE_ROUTER_URL=http://127.0.0.1:3425/v1",
      });

  CHECK(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  CHECK(result.stdout_text.find("gpt-4.1") != std::string::npos);
  CHECK(result.stdout_text.find("local-qwen") != std::string::npos);
  CHECK(result.stdout_text.find("default") != std::string::npos);
  CHECK(result.stdout_text.find("router") != std::string::npos);
  // Key sources are named, never printed.
  CHECK(result.stdout_text.find("PIKE_E2E_KEY") != std::string::npos);
  CHECK(result.stdout_text.find("sk-e2e-secret") == std::string::npos);
  CHECK(result.stdout_text.find("sk-env-secret") == std::string::npos);
  // The default model is marked.
  CHECK(result.stdout_text.find("*") != std::string::npos);
}

TEST_CASE("Models command E2E: an empty catalog is not an error") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-empty-XXXXXX");
  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
      });

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("models.json") != std::string::npos);
  CHECK(result.stderr_text.find("PIKE_BASE_URL") != std::string::npos);
}

TEST_CASE("Models command E2E: a malformed catalog fails with a typed diagnostic") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-bad-XXXXXX");
  const std::string pike_dir = xdg + "/pike";
  REQUIRE(::mkdir(pike_dir.c_str(), 0700) == 0);
  WriteFile(pike_dir + "/models.json", "{ broken");

  const RunResult result = RunPike(
      {"models"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
      });

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("ParseError") != std::string::npos);
}

TEST_CASE("Print mode E2E: PIKE_PROVIDER=openai without endpoints is a config error") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-openai-XXXXXX");
  const RunResult result = RunPike(
      {"--print", "hi"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_PROVIDER=openai",
      });

  CHECK(result.exit_code == 2);
  CHECK(result.stderr_text.find("PIKE_BASE_URL") != std::string::npos);
  CHECK(result.stderr_text.find("models.json") != std::string::npos);
}

TEST_CASE("Print mode E2E: PIKE_PROVIDER=openai maps live transport failures") {
  const std::string xdg = MakeTempDir("/tmp/pike-models-e2e-openai2-XXXXXX");
  // Port 1 is the tcpmux reserved port: nothing listens there, so the
  // connection is refused deterministically.
  const RunResult result = RunPike(
      {"--print", "hi"},
      {
          "HOME=/nonexistent-pike-e2e-home",
          "XDG_CONFIG_HOME=" + xdg,
          "PIKE_PROVIDER=openai",
          "PIKE_BASE_URL=http://127.0.0.1:1/v1",
      });

  CHECK(result.exit_code == 1);
  CHECK(result.stderr_text.find("Error[") != std::string::npos);
}
