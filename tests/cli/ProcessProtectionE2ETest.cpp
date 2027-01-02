#include <doctest/doctest.h>

#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;
using namespace pike::test::sse;

struct DumpProtectReadHeader {
  int open_err{0};
  int read_err{0};
  std::uint64_t size{0};
};

struct DumpProtectReadResult {
  int open_errno{0};
  int read_errno{0};
  std::string data{};

  [[nodiscard]] bool opened() const noexcept { return open_errno == 0; }
};

bool DumpProtectWriteFull(int fd, const char* data, std::size_t size) {
  std::size_t off = 0;
  while (off < size) {
    const ssize_t n = ::write(fd, data + off, size - off);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool DumpProtectReadFull(int fd, char* data, std::size_t size) {
  std::size_t off = 0;
  while (off < size) {
    const ssize_t n = ::read(fd, data + off, size - off);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

// Reads `path` in a separate second process so the kernel applies cross-process
// ptrace/proc access checks rather than same-process rules.
DumpProtectReadResult ReadProcFromSecondProcess(const std::string& path) {
  int fds[2]{-1, -1};
  if (::pipe(fds) != 0) {
    return {.open_errno = errno};
  }
  pike::UniqueFd rfd{fds[0]}, wfd{fds[1]};
  std::string storage;
  storage.reserve(65536U);
  const pid_t child = ::fork();
  if (child < 0) {
    return {.open_errno = errno};
  }
  if (child == 0) {
    rfd.Reset();
    DumpProtectReadHeader hdr{};
    pike::UniqueFd opened_fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (!opened_fd.Valid()) {
      hdr.open_err = errno;
    } else {
      std::array<char, 16384> chunk{};
      for (;;) {
        const ssize_t n = ::read(opened_fd.Get(), chunk.data(), chunk.size());
        if (n > 0) {
          storage.append(chunk.data(), static_cast<std::size_t>(n));
          if (storage.size() >= 65536U) break;
        } else if (n == 0) {
          break;
        } else if (errno != EINTR) {
          hdr.read_err = errno;
          break;
        }
      }
      opened_fd.Reset();
    }
    hdr.size = storage.size();
    bool ok = DumpProtectWriteFull(
        wfd.Get(), reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    if (!storage.empty()) {
      ok =
          DumpProtectWriteFull(wfd.Get(), storage.data(), storage.size()) && ok;
    }
    wfd.Reset();
    _exit(ok ? 0 : 1);
  }

  wfd.Reset();
  DumpProtectReadHeader hdr{};
  DumpProtectReadResult out{};
  const bool got_hdr = DumpProtectReadFull(
      rfd.Get(), reinterpret_cast<char*>(&hdr), sizeof(hdr));
  if (got_hdr && hdr.size > 0 && hdr.size <= 65536U) {
    out.data.resize(static_cast<std::size_t>(hdr.size));
    if (!DumpProtectReadFull(rfd.Get(), out.data.data(), out.data.size())) {
      out.data.clear();
    }
  }
  rfd.Reset();
  int st = 0;
  pid_t w = 0;
  do {
    w = ::waitpid(child, &st, 0);
  } while (w < 0 && errno == EINTR);
  if (!got_hdr || w != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    out.open_errno = EIO;
    return out;
  }
  out.open_errno = hdr.open_err;
  out.read_errno = hdr.read_err;
  return out;
}

// Finds the child of this test thread whose cmdline contains `marker` (passed
// as a unique --agent-dir argument) and is therefore a live `pike` process.
pid_t FindDumpProtectHostPid(std::string_view marker) {
  const auto children = pike::ReadFileToString(
      "/proc/self/task/" + std::to_string(::gettid()) + "/children");
  if (!children.has_value()) return -1;
  const std::string_view text{*children};
  std::size_t pos = 0;
  while (pos < text.size()) {
    while (pos < text.size() && text[pos] == ' ') ++pos;
    std::size_t end = pos;
    while (end < text.size() && text[end] != ' ') ++end;
    if (end > pos) {
      long pid_val = 0;
      const auto [ptr, ec] =
          std::from_chars(text.data() + pos, text.data() + end, pid_val);
      if (ec == std::errc{} && ptr == text.data() + end && pid_val > 1) {
        const auto cmd = pike::ReadFileToString(
            "/proc/" + std::to_string(pid_val) + "/cmdline");
        if (cmd.has_value() && cmd->find(marker) != std::string::npos) {
          return static_cast<pid_t>(pid_val);
        }
      }
    }
    pos = end + 1;
  }
  return -1;
}

struct DumpProtectLiveHost {
  IsolatedSafetyEnv env{};
  pike::EventLoop loop{};
  HostTestClient client{loop};
  pid_t pid{-1};

  explicit DumpProtectLiveHost(std::vector<std::string> extra_env = {}) {
    const std::string marker = env.root.Path() + "/live-agent";
    std::vector<std::string> child_env{
        "HOME=" + env.home,
        "PIKE_CONFIG_DIR=" + env.config,
        "PIKE_DATA_DIR=" + env.data,
        "PIKE_STATE_DIR=" + env.state,
        "PIKE_SESSION_DIR=" + marker + "-sessions",
        "PIKE_PROVIDER=mock",
    };
    for (auto& kv : extra_env) child_env.push_back(std::move(kv));
    const bool spawned =
        client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                           "--no-hooks", "--agent-dir", marker},
                          child_env, env.ws);
    REQUIRE(spawned);
    client.SendRequest("init", "initialize", [](pike::json::Writer& w) {
      w.Field("protocol_version", pike::cli::kHostProtocolVersion);
    });
    REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
    pid = FindDumpProtectHostPid(marker);
    REQUIRE(pid > 1);
  }

  void ShutdownCleanly() {
    client.CloseStdin();
    const auto exited = client.WaitForExit(10s);
    CAPTURE(client.Stderr());
    REQUIRE(exited.has_value());
    CHECK(exited->reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(exited->exit_code == 0);
  }
};

void CheckProtectedProcPathsRefused(pid_t pid) {
  const std::string base = "/proc/" + std::to_string(pid) + "/";
  // Positive control: the process exists and non-secret metadata is readable,
  // so refusals below come from protection rather than a vanished process.
  const auto cmdline = ReadProcFromSecondProcess(base + "cmdline");
  CAPTURE(cmdline.open_errno);
  REQUIRE(cmdline.opened());

  const auto denied = [](const DumpProtectReadResult& r) {
    return r.open_errno == EACCES || r.open_errno == EPERM;
  };

  const auto environ = ReadProcFromSecondProcess(base + "environ");
  CAPTURE(environ.open_errno);
  CHECK(denied(environ));
  CHECK(environ.data.empty());

  const auto maps = ReadProcFromSecondProcess(base + "maps");
  CAPTURE(maps.open_errno);
  CHECK(denied(maps));
  CHECK(maps.data.empty());

  const auto mem = ReadProcFromSecondProcess(base + "mem");
  CAPTURE(mem.open_errno);
  CHECK(denied(mem));
  CHECK(mem.data.empty());
}

pike::ProcDriver::Outcome RunLauncherWithPike(
    const std::vector<std::string>& launcher_flags,
    const std::vector<std::string>& pike_args,
    const std::vector<std::string>& env_set, const std::string& cwd) {
  pike::EventLoop loop;
  pike::ProcDriver drv{loop};
  std::vector<std::string> argv{TestLauncherBin()};
  argv.insert(argv.end(), launcher_flags.begin(), launcher_flags.end());
  argv.push_back(PikeBin());
  argv.insert(argv.end(), pike_args.begin(), pike_args.end());

  pike::ProcDriver::SpawnConfig cfg;
  cfg.retain_output = true;
  cfg.working_directory = cwd;
  cfg.deadline = pike::EventLoop::Now() + 10s;
  cfg.env_unset = {"ANTHROPIC_API_KEY",  "OPENAI_API_KEY", "GEMINI_API_KEY",
                   "OPENROUTER_API_KEY", "PIKE_MOCK_SSE",  "PIKE_MOCK_SSE_DIR",
                   "ALL_PROXY",          "HTTP_PROXY",     "HTTPS_PROXY",
                   "all_proxy",          "http_proxy",     "https_proxy"};
  for (const auto& kv : env_set) {
    const auto eq = kv.find('=');
    if (eq != std::string::npos) {
      cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  return RunCmd(loop, drv, std::move(argv), std::move(cfg), {}, 10s);
}

// Returns the entry count, or -1 on a filesystem error so inspection errors
// fail the emptiness check rather than passing vacuously.
int CountDirEntries(const std::filesystem::path& dir) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(dir, ec);
  if (ec) return -1;
  if (!exists) return 0;
  std::size_t count = 0;
  std::filesystem::directory_iterator it(dir, ec), end;
  while (!ec && it != end) {
    ++count;
    it.increment(ec);
  }
  if (ec) return -1;
  return static_cast<int>(count);
}

}  // namespace

TEST_CASE("Pike refuses a second process reading its environment and memory") {
  SUBCASE("live process refuses environ, maps and mem reads from a sibling") {
    DumpProtectLiveHost host;
    CheckProtectedProcPathsRefused(host.pid);
    host.ShutdownCleanly();
  }

  SUBCASE("environment variables cannot turn off protection") {
    DumpProtectLiveHost host{{"PIKE_PROCESS_DUMPABLE=1", "PIKE_DUMPABLE=1",
                              "PIKE_ALLOW_DUMP=1", "PIKE_ALLOW_CORE_DUMPS=1",
                              "PIKE_DISABLE_DUMP_PROTECTION=1"}};
    CheckProtectedProcPathsRefused(host.pid);
    host.ShutdownCleanly();
  }
}

TEST_CASE("Model shell commands cannot read the parent Pike environment") {
  IsolatedSafetyEnv env;
  TempDir scripts;
  const std::array<std::string, 2> turns{
      BashTurn(
          "b_env",
          R"({"command":"cat /proc/$PPID/environ > environ.copy 2>/dev/null; cat /proc/$PPID/maps > maps.copy 2>/dev/null; printf 'shell-ran' > shell-ran.txt"})"),
      ChatTurn("Shell inspection finished.")};
  WriteTurns(scripts.Path(), turns);

  const std::string synthetic_secret =
      "synthetic-pike-env-secret-" + std::to_string(::getpid());
  const std::vector<std::string> child_env{
      "PATH=/usr/bin:/bin",
      "HOME=" + env.home,
      "PIKE_CONFIG_DIR=" + env.config,
      "PIKE_DATA_DIR=" + env.data,
      "PIKE_STATE_DIR=" + env.state,
      "PIKE_SESSION_DIR=" + env.root.Path() + "/sessions",
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_SSE_DIR=" + scripts.Path(),
      R"(PIKE_MOCK_MODELS=[{"id":"mock-a","provider":"mock","context_window":128000}])",
      "PIKE_TEST_SYNTHETIC_TOKEN=" + synthetic_secret,
  };

  const auto r = RunPike(
      {"-p", "--no-session", "--no-mcp", "--no-hooks", "--provider", "mock",
       "--model", "mock/mock-a", "--tools", "bash", "Inspect your environment"},
      child_env, env.ws);
  CAPTURE(r.stderr_text);
  REQUIRE(r.exit_code == 0);
  CHECK(r.stdout_text.find("Shell inspection finished.") != std::string::npos);

  // Shell itself ran normally and produced its expected side effect.
  CHECK(ReadFileOrEmpty(env.ws + "/shell-ran.txt") == "shell-ran");

  // Neither copy contains Pike's environment or memory map contents.
  CHECK(ReadFileOrEmpty(env.ws + "/environ.copy").find(synthetic_secret) ==
        std::string::npos);
  CHECK(ReadFileOrEmpty(env.ws + "/environ.copy").empty());
  CHECK(ReadFileOrEmpty(env.ws + "/maps.copy").empty());
}

TEST_CASE(
    "Pike exits 2 with a diagnostic when dump protection fails at startup") {
  SUBCASE("launcher without the fault filter starts pike normally") {
    IsolatedSafetyEnv env;
    const auto ok = RunLauncherWithPike({}, {"--version"}, {}, env.ws);
    CHECK(ok.reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(ok.exit_code == 0);
    CHECK(ok.stdout_data.find("pike") != std::string::npos);
  }

  SUBCASE("version command fails with exit 2 and a clear stderr diagnostic") {
    IsolatedSafetyEnv env;
    const auto r = RunLauncherWithPike({"--deny-pr-set-dumpable"},
                                       {"--version"}, {}, env.ws);
    CAPTURE(r.stderr_data);
    CHECK(r.reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(r.exit_code == 2);
    CHECK(r.stdout_data.empty());
    CHECK(r.stderr_data.find("dump") != std::string::npos);
  }

  SUBCASE(
      "prompt invocation fails before any inference request or session write") {
    IsolatedSafetyEnv env;
    const std::string capture_dir = env.root.Path() + "/captures";
    const std::string session_dir = env.root.Path() + "/sessions";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(capture_dir, ec));
    REQUIRE_FALSE(ec);
    REQUIRE(std::filesystem::create_directories(session_dir, ec));
    REQUIRE_FALSE(ec);

    const auto r = RunLauncherWithPike(
        {"--deny-pr-set-dumpable"}, {"-p", "Inspect your environment"},
        {"PATH=/usr/bin:/bin", "HOME=" + env.home,
         "PIKE_CONFIG_DIR=" + env.config, "PIKE_DATA_DIR=" + env.data,
         "PIKE_STATE_DIR=" + env.state, "PIKE_SESSION_DIR=" + session_dir,
         "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "PIKE_MOCK_CAPTURE_DIR=" + capture_dir},
        env.ws);

    CAPTURE(r.stderr_data);
    CHECK(r.reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(r.exit_code == 2);
    CHECK(r.stdout_data.empty());
    CHECK(r.stderr_data.find("dump") != std::string::npos);
    CHECK(CountDirEntries(capture_dir) == 0);
    CHECK(CountDirEntries(session_dir) == 0);
  }
}
