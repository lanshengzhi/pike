#include "HostClient.hpp"
#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;
using namespace pike::test::sse;

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizerActive = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizerActive = true;
#else
constexpr bool kAddressSanitizerActive = false;
#endif
#else
constexpr bool kAddressSanitizerActive = false;
#endif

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
      const auto worker_cmd = pike::ReadFileToString(
          "/proc/" + std::to_string(worker_pid) + "/cmdline");
      if (worker_cmd.has_value() &&
          worker_cmd->find(pike::tools::kInternalCodemodeWorkerFlag) !=
              std::string::npos) {
        return WorkerProcessPair{host_pid, worker_pid};
      }
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("Codemode worker runs under its system call filter") {
  IsolatedSafetyEnv env;
  TempDir scripts;
  WriteTurns(
      scripts.Path(),
      std::array{
          CodemodeTurn("tc_filter",
                       "const r = await tools.bash({command: 'printf ok'});"
                       "return String(6 * 7) + ':' + r.output;"),
          ChatTurn("Script complete."),
      });

  // Override PIKE_CODEMODE_SECCOMP to empty so an ambient "off" value cannot
  // mask removal of the production seccomp filter.
  const std::vector<std::string> child_env{
      "HOME=" + env.home,
      "PIKE_AGENT_DIR=",
      "PIKE_CONFIG_DIR=" + env.config,
      "PIKE_DATA_DIR=" + env.data,
      "PIKE_STATE_DIR=" + env.state,
      "PIKE_WORKSPACE=" + env.ws,
      "PIKE_CODEMODE_SECCOMP=",
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_SSE_DIR=" + scripts.Path(),
      R"(PIKE_MOCK_MODELS=[{"id":"mock-a","provider":"mock","context_window":128000}])",
  };

  pike::EventLoop loop;
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--no-hooks", "--tools",
       "+codemode", "--provider", "mock", "--model", "mock/mock-a"},
      child_env, env.ws));

  client.SendRequest("init", "initialize", [](pike::json::Writer& w) {
    w.Field("protocol_version", pike::cli::kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  // Require approval for the nested bash call so the real Codemode worker stays
  // alive and parked after hardening while /proc is inspected without a race.
  client.SendRequest("ep", "set_execution_policy", [](pike::json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "approval_required");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("ep")).GetBool("success") == true);

  client.SendRequest("p1", "submit_prompt", [](pike::json::Writer& w) {
    w.Field("prompt", "run codemode filter check");
  });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);

  std::vector<std::string> frames;
  const auto req = ParseJson(client.WaitHostRequest("tool_approval", &frames));
  const std::string approval_id{req.GetString("id").value_or("")};
  REQUIRE_FALSE(approval_id.empty());
  CHECK(JsonPath(req, "payload").GetString("tool_name") == "bash");

  const auto pair = FindHostedCodemodeWorker();
  REQUIRE(pair.has_value());
  const auto no_new_privs = ReadStatusInt(pair->worker_pid, "NoNewPrivs");
  REQUIRE(no_new_privs.has_value());
  CHECK(*no_new_privs == 1);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
  const auto host_filters = ReadStatusInt(pair->host_pid, "Seccomp_filters");
  const auto worker_filters =
      ReadStatusInt(pair->worker_pid, "Seccomp_filters");
  REQUIRE(host_filters.has_value());
  REQUIRE(worker_filters.has_value());
  CAPTURE(*host_filters);
  CAPTURE(*worker_filters);
  CHECK(*worker_filters == *host_filters + (kAddressSanitizerActive ? 0 : 1));
  if (!kAddressSanitizerActive &&
      ReadStatusInt(pair->host_pid, "Seccomp") == std::optional<int>{0}) {
    CHECK(ReadStatusInt(pair->worker_pid, "Seccomp") == std::optional<int>{2});
  }
#else
  MESSAGE(
      "Seccomp worker filter is only installed on Linux x86_64 and aarch64; "
      "verified ordinary script execution and NoNewPrivs only");
#endif

  // Approve the nested tool call and confirm ordinary script execution
  // finishes.
  client.SendHostResponseOk(approval_id, [](pike::json::Writer& w) {
    w.Field("decision", "accept");
  });
  const auto finished = ParseJson(client.WaitPatch("run_finished", &frames));
  CHECK(JsonPath(finished, "patch").GetString("outcome") == "completed");

  bool saw_script_result = false;
  for (const std::string& line : frames) {
    if (line.find("42:ok") != std::string::npos) {
      saw_script_result = true;
    }
  }
  CHECK(saw_script_result);

  client.CloseStdin();
  const auto exited = client.WaitForExit(10s);
  CAPTURE(client.Stderr());
  REQUIRE(exited.has_value());
  CHECK(exited->reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(exited->exit_code == 0);
}
