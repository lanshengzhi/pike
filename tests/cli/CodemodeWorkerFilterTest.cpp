#include "HostClient.hpp"
#include "HttpTestRequest.hpp"
#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;
using namespace pike::test::sse;

std::optional<int> ParseInt(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1U);
  }
  int value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr == text.data()) {
    return std::nullopt;
  }
  return value;
}

std::optional<int> ReadStatusInt(pid_t pid, std::string_view field) {
  const auto content =
      pike::ReadFileToString("/proc/" + std::to_string(pid) + "/status");
  if (!content.has_value()) {
    return std::nullopt;
  }
  const std::string_view text{*content};
  for (std::size_t pos = 0U; pos < text.size();) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    if (line.starts_with(field) && line.size() > field.size() &&
        line[field.size()] == ':') {
      return ParseInt(line.substr(field.size() + 1U));
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return std::nullopt;
}

std::vector<pid_t> ReadChildPids(pid_t parent_pid, pid_t tid) {
  std::vector<pid_t> out;
  const std::string path = "/proc/" + std::to_string(parent_pid) + "/task/" +
                           std::to_string(tid) + "/children";
  const auto children = pike::ReadFileToString(path);
  if (!children.has_value()) {
    return out;
  }
  const std::string_view text{*children};
  for (std::size_t pos = 0U; pos < text.size();) {
    while (pos < text.size() &&
           (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n')) {
      ++pos;
    }
    const std::size_t start = pos;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
      ++pos;
    }
    if (pos == start) {
      break;
    }
    const auto pid = ParseInt(text.substr(start, pos - start));
    if (pid.has_value() && *pid > 1) {
      out.push_back(static_cast<pid_t>(*pid));
    }
  }
  return out;
}

struct WorkerProcessPair {
  pid_t host_pid{-1};
  pid_t worker_pid{-1};
};

// Finds the live `pike --mode host` child spawned by this test and its live
// `pike --internal-codemode-worker` child process.
std::optional<WorkerProcessPair> FindHostedCodemodeWorker() {
  for (const pid_t host_pid : ReadChildPids(::getpid(), ::gettid())) {
    const auto host_cmd = pike::ReadFileToString(
        "/proc/" + std::to_string(host_pid) + "/cmdline");
    if (!host_cmd.has_value() ||
        host_cmd->find("--mode") == std::string::npos) {
      continue;
    }
    for (const pid_t worker_pid : ReadChildPids(host_pid, host_pid)) {
      const std::string proc = "/proc/" + std::to_string(worker_pid);
      const auto worker_cmd = pike::ReadFileToString(proc + "/cmdline");
      struct stat expected{};
      struct stat actual{};
      if (worker_cmd &&
          worker_cmd->ends_with(
              std::string{"\0", 1} +
              std::string{pike::tools::kInternalCodemodeWorkerFlag} + '\0') &&
          ::stat(ResolveHostTestPikeBin().c_str(), &expected) == 0 &&
          ::stat((proc + "/exe").c_str(), &actual) == 0 &&
          expected.st_dev == actual.st_dev &&
          expected.st_ino == actual.st_ino) {
        return WorkerProcessPair{host_pid, worker_pid};
      }
    }
  }
  return std::nullopt;
}

void RunWorker(std::optional<std::string> zone, std::string_view key_name,
               const std::function<void(const WorkerProcessPair&)>& inspect,
               std::string_view expected_time = {},
               std::string_view extra_headers = "{}",
               std::string_view mcp = {}) {
  IsolatedCliEnv cli;
  pike::EventLoop loop;
  std::size_t posts = 0;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) -> pike::testing::HttpResponseScript {
        if (request.starts_with("GET ")) return JsonResponse(R"({"data":[]})");
        const auto post = pike::testing::ParseRecordedRequest(request);
        const std::string key = key_name == "TZ" ? *zone : "synthetic-key";
        CHECK(post.Header("authorization") == "Bearer " + key);
        if (++posts == 1) {
          return SseResponse({CodemodeTurn(
              "tc_env",
              "await tools.bash({command: 'printf ok'});"
              "return 'zone=' + new Date(0).getTimezoneOffset() + ',' +"
              "new Date('2024-07-01T00:00:00Z').getTimezoneOffset();")});
        }
        if (!expected_time.empty()) {
          CAPTURE(expected_time);
          CHECK(post.body.contains(expected_time));
        }
        return SseResponse({ChatTurn("Done.")});
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
      server.BaseUrl() + R"(","api_key_env":")" + std::string{key_name} +
      R"(","extra_headers":)" + std::string{extra_headers} +
      R"(,"models":[{"id":"m","context_window":128000}]}}})");
  auto child_env =
      cli.Env({"FIXTURE_INPUT=synthetic-key", "WORKER_MARKER=unrelated",
               "PIKE_CODEMODE_SECCOMP=off"});
  if (zone) child_env.emplace_back("TZ=" + *zone);
  std::vector<std::string> args{
      "--mode",    "host",       "--no-session", "--no-hooks", "--tools",
      "+codemode", "--provider", "gw",           "--model",    "gw/m"};
  if (mcp.empty()) {
    args.emplace_back("--no-mcp");
  } else {
    WriteFile(cli.ConfigDir() + "/mcp.json", mcp);
  }
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(args, child_env, cli.Root(),
                            /*inherit_environment=*/false));
  client.SendRequest("init", "initialize", [](pike::json::Writer& w) {
    w.Field("protocol_version", pike::cli::kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  const auto snapshot = client.WaitEvent("snapshot");
  if (!mcp.empty()) CHECK(snapshot.contains("fixture"));
  client.SendRequest("ep", "set_execution_policy", [](pike::json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "approval_required");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("ep")).GetBool("success") == true);
  client.SendRequest("p1", "submit_prompt", [](pike::json::Writer& w) {
    w.Field("prompt", "run codemode environment check");
  });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);
  // Keep the real Worker parked while inspecting its process state.
  const auto approval = ParseJson(client.WaitHostRequest("tool_approval"));
  CHECK(JsonPath(approval, "payload").GetString("tool_name") == "bash");
  const auto pair = FindHostedCodemodeWorker();
  REQUIRE(pair.has_value());
  inspect(*pair);
  client.SendHostResponseOk(
      std::string{approval.GetString("id").value()},
      [](pike::json::Writer& w) { w.Field("decision", "accept"); });
  const auto finished = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(finished, "patch").GetString("outcome") == "completed");
  CHECK(posts == 2);
  client.CloseStdin();
  const auto exited = client.WaitForExit(10s);
  REQUIRE(exited.has_value());
  CHECK(exited->exit_code == 0);
}

std::string WorkerEnvironment(const WorkerProcessPair& pair) {
  const auto env = pike::ReadFileToString(
      "/proc/" + std::to_string(pair.worker_pid) + "/environ");
  REQUIRE(env.has_value());
  return *env;
}

std::string SystemOffsets() {
  const ScopedEnv unset_zone{"TZ"};
  const auto offset = [](std::time_t seconds) {
    std::tm local{};
    REQUIRE(::localtime_r(&seconds, &local) != nullptr);
    return std::to_string(-local.tm_gmtoff / 60);
  };
  ::tzset();
  return "zone=" + offset(0) + "," + offset(1719792000);
}

}  // namespace

TEST_CASE("Codemode Worker starts without inherited environment") {
  RunWorker(
      "UTC0", "FIXTURE_INPUT",
      [](const auto& pair) {
        const auto env = WorkerEnvironment(pair);
        CHECK_FALSE(env.contains("FIXTURE_INPUT="));
        CHECK_FALSE(env.contains("WORKER_MARKER="));
        CHECK(env == std::string{"TZ=UTC0\0", 8});
      },
      "zone=0,0");
}

TEST_CASE("Codemode Worker uses only an eligible time zone") {
  SUBCASE("named zone with seasonal offsets") {
    RunWorker(
        "America/New_York", "FIXTURE_INPUT",
        [](const auto& pair) {
          CHECK(WorkerEnvironment(pair) ==
                std::string{"TZ=America/New_York\0", 20});
        },
        "zone=300,240");
  }
  SUBCASE("TZ names the provider credential") {
    RunWorker(
        "UTC0", "TZ",
        [](const auto& pair) { CHECK(WorkerEnvironment(pair).empty()); },
        SystemOffsets());
  }
  SUBCASE("a different provider header references TZ") {
    RunWorker(
        "UTC0", "FIXTURE_INPUT",
        [](const auto& pair) { CHECK(WorkerEnvironment(pair).empty()); },
        SystemOffsets(), R"({"x-fixture":"prefix-${TZ}"})");
  }
  SUBCASE("a credential command can read TZ") {
    RunWorker(
        "UTC0", "FIXTURE_INPUT",
        [](const auto& pair) { CHECK(WorkerEnvironment(pair).empty()); },
        SystemOffsets(), R"({"x-fixture":"!printf %s \"$TZ\""})");
  }
  SUBCASE("a configured MCP service references TZ") {
    RunWorker(
        "UTC0", "FIXTURE_INPUT",
        [](const auto& pair) { CHECK(WorkerEnvironment(pair).empty()); },
        SystemOffsets(), "{}",
        R"({"mcp_servers":{"fixture":{"url":"http://127.0.0.1:1/mcp","enabled":false,"headers":{"Authorization":"Bearer ${TZ}"}}}})");
  }
  SUBCASE("escaped reference is a literal") {
    RunWorker(
        "UTC0", "FIXTURE_INPUT",
        [](const auto& pair) {
          CHECK(WorkerEnvironment(pair) == std::string{"TZ=UTC0\0", 8});
        },
        "zone=0,0", R"({"x-fixture":"$$TZ"})");
  }
  SUBCASE("absent or invalid zone uses system time") {
    for (const auto& zone : std::vector<std::optional<std::string>>{
             std::nullopt, "UTC+4\n", "UTC+4\x7f", std::string(257, 'A')}) {
      CAPTURE(zone.value_or("absent"));
      RunWorker(
          zone, "FIXTURE_INPUT",
          [](const auto& pair) { CHECK(WorkerEnvironment(pair).empty()); },
          SystemOffsets());
    }
  }
  SUBCASE("256 bytes are allowed") {
    const std::string zone(256, 'A');
    RunWorker(zone, "FIXTURE_INPUT", [&](const auto& pair) {
      CHECK(WorkerEnvironment(pair) == "TZ=" + zone + '\0');
    });
  }
}

TEST_CASE("Codemode Worker closes inherited descriptors") {
  TempDir dir;
  const pike::UniqueFd fd{::open(dir.Path().c_str(), O_RDONLY | O_DIRECTORY)};
  REQUIRE(fd.Valid());
  RunWorker(std::nullopt, "FIXTURE_INPUT", [&](const auto& pair) {
    const std::string suffix = "/fd/" + std::to_string(fd.Get());
    struct stat worker{};
    const int result = ::stat(
        ("/proc/" + std::to_string(pair.worker_pid) + suffix).c_str(), &worker);
    const int error = errno;
    CHECK(result == -1);
    CHECK(error == ENOENT);
  });
}

TEST_CASE("Codemode Worker applies process limits before running scripts") {
  struct RestoreFilesLimit {
    struct rlimit saved{};
    ~RestoreFilesLimit() { (void)::setrlimit(RLIMIT_NOFILE, &saved); }
  } files;
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &files.saved) == 0);
  SUBCASE("ordinary launch") {}
  SUBCASE("tighter inherited soft limit") {
    auto limit = files.saved;
    limit.rlim_cur = std::min<rlim_t>(limit.rlim_cur, 48);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &limit) == 0);
  }
  RunWorker(std::nullopt, "FIXTURE_INPUT", [](const auto& pair) {
    const auto limits = pike::ReadFileToString(
        "/proc/" + std::to_string(pair.worker_pid) + "/limits");
    REQUIRE(limits.has_value());
    const auto check_limit = [&](std::string_view name, int resource,
                                 rlim_t cap) {
      struct rlimit parent{};
      REQUIRE(::getrlimit(resource, &parent) == 0);
      const auto pos = limits->find(name);
      REQUIRE(pos != std::string::npos);
      std::istringstream line{limits->substr(pos + name.size())};
      std::string actual_soft;
      std::string actual_hard;
      line >> actual_soft >> actual_hard;
      CAPTURE(name);
      CHECK(actual_soft == std::to_string(std::min(parent.rlim_cur, cap)));
      CHECK(actual_hard == std::to_string(std::min(parent.rlim_max, cap)));
    };
    check_limit("Max core file size", RLIMIT_CORE, 0);
    check_limit("Max open files", RLIMIT_NOFILE, 64);
    if (!kAddressSanitizerActive) {
      check_limit("Max processes", RLIMIT_NPROC, 0);
      check_limit("Max address space", RLIMIT_AS, 536870912);
    }
  });
}

TEST_CASE("Codemode worker runs under its system call filter") {
  RunWorker(
      std::nullopt, "FIXTURE_INPUT",
      [](const auto& pair) {
        const auto no_new_privs = ReadStatusInt(pair.worker_pid, "NoNewPrivs");
        REQUIRE(no_new_privs.has_value());
        CHECK(*no_new_privs == 1);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
        const auto host_filters =
            ReadStatusInt(pair.host_pid, "Seccomp_filters");
        const auto worker_filters =
            ReadStatusInt(pair.worker_pid, "Seccomp_filters");
        REQUIRE(host_filters.has_value());
        REQUIRE(worker_filters.has_value());
        CAPTURE(*host_filters);
        CAPTURE(*worker_filters);
        CHECK(*worker_filters ==
              *host_filters + (kAddressSanitizerActive ? 0 : 1));
        if (!kAddressSanitizerActive &&
            ReadStatusInt(pair.host_pid, "Seccomp") == std::optional<int>{0}) {
          CHECK(ReadStatusInt(pair.worker_pid, "Seccomp") ==
                std::optional<int>{2});
        }
#else
        MESSAGE(
            "Seccomp worker filter is only installed on Linux x86_64 and "
            "aarch64; "
            "verified ordinary script execution and NoNewPrivs only");
#endif
      },
      SystemOffsets());
}
