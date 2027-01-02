#include "HostClient.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <string>
#include <utility>

namespace {
using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

// A write lease holds a conflicting open in the kernel until we release it.
// F_GETLEASE reports the requested downgrade as soon as the opener arrives.
UniqueFd HoldOpen(const std::string& path) {
  WriteFile(path, "late\n");
  UniqueFd fd{::open(path.c_str(), O_RDWR | O_CLOEXEC)};
  REQUIRE(fd.Valid());
  REQUIRE(::fcntl(fd.Get(), F_SETLEASE, F_WRLCK) == 0);
  return fd;
}

void StartSingleCpuHost(HostTestClient& host, const IsolatedCliEnv& cli) {
  cpu_set_t original{};
  REQUIRE(::sched_getaffinity(0, sizeof(original), &original) == 0);
  cpu_set_t one{};
  for (std::size_t cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &original)) {
      CPU_SET(cpu, &one);
      break;
    }
  }
  REQUIRE(::sched_setaffinity(0, sizeof(one), &one) == 0);
  const bool started = host.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--provider", "oai",
       "--model", "oai/test-m", "--tools", "+grep"},
      cli.Env(), cli.Root());
  REQUIRE(::sched_setaffinity(0, sizeof(original), &original) == 0);
  REQUIRE(started);
  host.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", cli::kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  REQUIRE(ParseJson(host.WaitResponse("init")).GetBool("success") == true);
}
}  // namespace

TEST_CASE("Host stays responsive with held search files") {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient host{loop};
  bool first = true;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) {
        if (req.starts_with("GET ")) return sse::JsonResponse(R"({"data":[]})");
        if (std::exchange(first, false)) {
          return sse::SseResponse({sse::ToolCallTurn(
              {{.id = "one",
                .name = "grep",
                .arguments = R"({"pattern":"late","path":"one.txt"})"},
               {.id = "two",
                .name = "grep",
                .arguments = R"({"pattern":"late","path":"two.txt"})"}})});
        }
        return sse::SseResponse(
            {sse::ToolCallTurn({{.id = "ordinary",
                                 .name = "read",
                                 .arguments = R"({"path":"ordinary.txt"})"}})});
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"test-m","context_window":128000}]}}})");
  WriteFile(cli.Root() + "/ordinary.txt", "ordinary\n");
  StartSingleCpuHost(host, cli);

  struct sigaction ignored{};
  struct sigaction previous{};
  ignored.sa_handler = SIG_IGN;
  REQUIRE(::sigaction(SIGIO, &ignored, &previous) == 0);
  auto one = HoldOpen(cli.Root() + "/one.txt");
  auto two = HoldOpen(cli.Root() + "/two.txt");
  host.SendRequest("prompt", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Read the late files");
  });
  REQUIRE(ParseJson(host.WaitResponse("prompt")).GetBool("success") == true);
  (void)host.WaitPatch("tool_started");
  (void)host.WaitPatch("tool_started");
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ::fcntl(one.Get(), F_GETLEASE) == F_RDLCK ||
               ::fcntl(two.Get(), F_GETLEASE) == F_RDLCK;
      },
      5s));
  SUBCASE("a queued search expires before the held open returns") {
    // The kernel lease keeps the first grep blocked while the second waits
    // for a search slot. Release after the production worker deadline and
    // inspect both public results from the completed batch.
    bool release = false;
    (void)loop.ScheduleTimerAfter(31s, [&] { release = true; });
    REQUIRE(PumpUntil(loop, [&] { return release; }, 35s));
    const bool first_held = ::fcntl(one.Get(), F_GETLEASE) == F_RDLCK;
    const bool second_held = ::fcntl(two.Get(), F_GETLEASE) == F_RDLCK;
    REQUIRE(first_held != second_held);
    const auto waiting_id = first_held ? "two" : "one";
    (void)one.Close();
    (void)two.Close();
    const auto timed_out = host.ReadUntil(
        [waiting_id](json::View frame) {
          const auto patch = frame.Find("patch");
          return patch.GetString("kind") == "tool_completed" &&
                 patch.GetString("tool_call_id") == waiting_id;
        },
        nullptr, 5s);
    REQUIRE(timed_out.has_value());
    const auto result = ParseJson(*timed_out);
    const auto& record = JsonPath(result, "patch", "record");
    CHECK(record.GetString("effect") == "not_started");
    CHECK(record.GetString("error_code") == "Busy");
    CheckHas(record.GetString("error_message").value_or(""), "did not run");
    host.CloseStdin();
    REQUIRE(host.WaitForExit(5s).has_value());
  }
  SUBCASE("after interrupting the searches") {
    host.SendRequest("interrupt", "interrupt_run");
    REQUIRE(ParseJson(host.WaitResponse("interrupt")).GetBool("success") ==
            true);
    (void)host.WaitPatch("run_finished");
    SUBCASE("an ordinary read can use the reserved worker") {
      host.SendRequest("next", "submit_prompt", [](json::Writer& w) {
        w.Field("prompt", "Read ordinary.txt");
      });
      REQUIRE(ParseJson(host.WaitResponse("next")).GetBool("success") == true);
      const auto ordinary = host.ReadUntil(
          [](json::View frame) {
            const auto patch = frame.Find("patch");
            return patch.GetString("kind") == "tool_completed" &&
                   patch.Find("record").GetString("tool_call_id") == "ordinary";
          },
          nullptr, 5s);
      REQUIRE(ordinary.has_value());
      const auto result = ParseJson(*ordinary);
      CHECK(JsonPath(result, "patch", "record").GetBool("success") == true);
    }
    SUBCASE("closing stdin bounds cleanup even if a worker is still blocked") {
      const auto start = EventLoop::Now();
      host.CloseStdin();
      const auto exit = host.WaitForExit(5s);
      REQUIRE(exit.has_value());
      CHECK(exit->reason == ProcDriver::ExitReason::kExited);
      CHECK(EventLoop::Now() - start < 4s);
    }
  }
  REQUIRE(::sigaction(SIGIO, &previous, nullptr) == 0);
}
