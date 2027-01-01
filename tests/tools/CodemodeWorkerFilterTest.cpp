#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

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
  auto content =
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

pid_t FindWorkerChild() {
  const std::string children_path =
      "/proc/self/task/" + std::to_string(::gettid()) + "/children";
  const auto children = pike::ReadFileToString(children_path);
  if (!children.has_value()) {
    return -1;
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
    if (!pid.has_value() || *pid <= 1) {
      continue;
    }
    const auto cmdline =
        pike::ReadFileToString("/proc/" + std::to_string(*pid) + "/cmdline");
    if (cmdline.has_value() &&
        cmdline->find(pike::tools::kInternalCodemodeWorkerFlag) !=
            std::string::npos) {
      return static_cast<pid_t>(*pid);
    }
  }
  return -1;
}

std::optional<pike::json::Value> FindCompleteFrame(std::string_view output) {
  for (std::size_t pos = 0U; pos < output.size();) {
    const std::size_t nl = output.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? output.substr(pos)
                                      : output.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? output.size() : nl + 1U;
    if (line.empty()) {
      continue;
    }
    auto parsed = pike::json::Parse(line);
    if (!parsed.has_value()) {
      continue;
    }
    if (parsed->GetString("type") ==
        std::optional<std::string_view>{"complete"}) {
      return std::move(*parsed);
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("Codemode worker runs under its system call filter") {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  std::string stdout_text, stderr_text;
  std::optional<pike::ProcDriver::Outcome> outcome;
  pike::ProcDriver::SpawnConfig cfg;
  cfg.retain_output = false;
  cfg.stdin_pipe = true;
  cfg.deadline = pike::EventLoop::Now() + 10s;
  cfg.termination_grace = 200ms;
  cfg.env_unset = {"PIKE_CODEMODE_SECCOMP"};

  auto op = procs.Spawn(
      {pike::test::PikeBin(),
       std::string{pike::tools::kInternalCodemodeWorkerFlag}},
      cfg,
      [&](pike::ProcDriver::Stream stream, std::string_view data) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          stdout_text.append(data);
        } else {
          stderr_text.append(data);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        outcome = result;
      });
  REQUIRE(op.has_value());

  // Persistent script: hardening completes before the complete frame, and the
  // worker stays alive afterwards so /proc can be inspected without a race.
  const std::string start_frame =
      R"({"type":"start","code":"return 6 * 7;","timeout_ms":5000,)"
      R"("memory_limit_bytes":16777216,"max_stack_bytes":1048576,)"
      R"("max_output_chars":65536,"max_output_items":64,"max_tool_calls":4,)"
      R"("persistent":true,"callable_tools":[],"initial_store":{},)"
      R"("workspace_env":{"cwd":"/tmp","is_git_repo":false,"top_entries":[]},)"
      R"("pending_namespaces":[]})"
      "\n";
  const auto written = procs.WriteStdin(*op, start_frame);
  REQUIRE(written.has_value());
  REQUIRE(*written == start_frame.size());
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindCompleteFrame(stdout_text).has_value() ||
               outcome.has_value();
      },
      5s));
  const auto complete = FindCompleteFrame(stdout_text);
  CAPTURE(stdout_text);
  CAPTURE(stderr_text);
  REQUIRE(complete.has_value());
  CHECK(complete->GetString("script_stop") ==
        std::optional<std::string_view>{"completed"});
  CHECK(complete->GetString("return_value") ==
        std::optional<std::string_view>{"42"});
  CHECK(complete->GetBool("keep_alive") == std::optional<bool>{true});

  pid_t worker_pid = -1;
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        worker_pid = FindWorkerChild();
        return worker_pid > 0;
      },
      5s));
  const auto no_new_privs = ReadStatusInt(worker_pid, "NoNewPrivs");
  REQUIRE(no_new_privs.has_value());
  CHECK(*no_new_privs == 1);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
  const auto base_filters = ReadStatusInt(::getpid(), "Seccomp_filters");
  const auto worker_filters = ReadStatusInt(worker_pid, "Seccomp_filters");
  REQUIRE(base_filters.has_value());
  REQUIRE(worker_filters.has_value());
  CAPTURE(*base_filters);
  CAPTURE(*worker_filters);
  CHECK(*worker_filters == *base_filters + (kAddressSanitizerActive ? 0 : 1));
  if (!kAddressSanitizerActive &&
      ReadStatusInt(::getpid(), "Seccomp") == std::optional<int>{0}) {
    CHECK(ReadStatusInt(worker_pid, "Seccomp") == std::optional<int>{2});
  }
#else
  MESSAGE(
      "Seccomp worker filter is only installed on Linux x86_64 and aarch64; "
      "verified ordinary script execution and NoNewPrivs only");
#endif

  REQUIRE(procs.CloseStdin(*op).has_value());
  REQUIRE(pike::test::PumpUntil(loop, [&] { return outcome.has_value(); }, 5s));
  CHECK(outcome->reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(outcome->exit_code == 0);
}
