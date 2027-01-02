#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "pike/tools/CodemodeWorker.hpp"
#include "pike/tools/internal/WorkerCommand.hpp"
#include "pike/tools/internal/WorkerMessageLedger.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace pike::test;

std::string CallFrame(unsigned id, std::string_view path) {
  return R"({"type":"tool_call","call_id":)" + std::to_string(id) +
         R"(,"name":"write","arguments_json":"{\"path\":\")" +
         std::string{path} + R"(\",\"content\":\"ran\"}"})" + "\n";
}

// Four entries with one-byte keys fill the 1 MiB Store exactly.
std::map<std::string, std::string> FullStore() {
  const std::string value = "\"" + std::string(256 * 1024 - 3, 'v') + "\"";
  return {{"a", value}, {"b", value}, {"c", value}, {"d", value}};
}

constexpr std::string_view kComplete =
    R"({"type":"complete","script_stop":"completed","store_writes":{"ok":"1"}})"
    "\n";

void UseScriptedWorker(ToolHarness& h, bool linger = false) {
  std::vector<std::string> argv{"/proc/self/exe", "--scripted-worker",
                                h.Path("frames")};
  if (linger) argv.emplace_back("--linger");
  pike::tools::SetWorkerCommandForTests(h.pipeline, std::move(argv));
}

void CheckRejected(std::string frames, bool first_started = false,
                   std::map<std::string, std::string> initial = {}) {
  ToolHarness h;
  h.Write("frames", frames);
  UseScriptedWorker(h);
  const auto result = h.Call("codemode", MakeCodeArgs("return 1", 5000U),
                             "script", {.codemode_store = std::move(initial)});
  CHECK_FALSE(result.success);
  CHECK(ToolDetails(result).GetString("script_stop") == "worker_failed");
  CHECK(result.codemode_store_writes.empty());
  CHECK(std::filesystem::exists(h.Path("first")) == first_started);
  CHECK_FALSE(std::filesystem::exists(h.Path("later")));
}
}  // namespace

TEST_CASE(
    "Codemode rejects invalid Worker messages before further tool starts") {
  SUBCASE("reused call number") {
    CheckRejected(
        CallFrame(1, "first") + CallFrame(1, "later") + std::string{kComplete},
        true);
  }
  SUBCASE("zero call number") {
    CheckRejected(CallFrame(0, "later") + std::string{kComplete});
  }
  SUBCASE("first number must be one") {
    CheckRejected(CallFrame(2, "later") + std::string{kComplete});
  }
  SUBCASE("decreasing call number") {
    CheckRejected(CallFrame(1, "first") + CallFrame(3, "second") +
                      CallFrame(2, "later") + std::string{kComplete},
                  true);
  }
  SUBCASE("unlisted tool") {
    CheckRejected(
        R"({"type":"tool_call","call_id":1,"name":"missing","arguments_json":"{}"})"
        "\n" +
        CallFrame(2, "later") + std::string{kComplete});
  }
  SUBCASE("unknown tool in a connecting namespace") {
    ToolHarness h;
    h.pipeline.SetPendingNamespaceHooks(
        [] { return std::vector<std::string>{"slow"}; },
        [](std::string_view, std::move_only_function<void(bool)> done) {
          done(true);
          return pike::AsyncOp{};
        });
    h.Write(
        "frames",
        R"({"type":"tool_call","call_id":1,"name":"mcp__slow__missing","arguments_json":"{}"})"
        "\n" +
            CallFrame(2, "later") + std::string{kComplete});
    UseScriptedWorker(h);
    const auto result = h.Code("return 1", "script", 5000U);
    CHECK(ToolDetails(result).GetString("script_stop") == "worker_failed");
    CHECK_FALSE(std::filesystem::exists(h.Path("later")));
    CHECK(result.codemode_store_writes.empty());
  }
  SUBCASE("reused discovery number") {
    CheckRejected(
        R"({"type":"discover","request_id":1,"action":"search_tools"})"
        "\n" +
        CallFrame(1, "later") + std::string{kComplete});
  }
  SUBCASE("call after completion") {
    CheckRejected(std::string{kComplete} + CallFrame(1, "later"));
  }
  SUBCASE("duplicate completion") {
    CheckRejected(std::string{kComplete} + std::string{kComplete});
  }
  SUBCASE("invalid Store value") {
    CheckRejected(
        R"({"type":"complete","script_stop":"completed","store_writes":{"ok":"1","bad":"{not json"}})"
        "\n");
  }
  SUBCASE("invalid Store keys and values") {
    for (const std::string& entry : std::vector<std::string>{
             R"("":"1")", R"("line\nbreak":"1")", R"("_overflow":"1")",
             R"("key":"1","key":"2")", R"("key":"{\"a\":1,\"a\":2}")",
             R"("key":"9007199254740992")", R"("key":"1e-324")",
             R"("key":"1.00000000000000001")", R"("key":"0e1001")",
             "\"key\":\"0." + std::string(128, '0') + "1\"",
             "\"" + std::string(257, 'k') + "\":\"1\"",
             "\"key\":\"" + std::string(65, '[') + "0" + std::string(65, ']') +
                 "\"",
             "\"key\":\"\\\"" + std::string(256 * 1024, 'v') + "\\\"\""}) {
      INFO(entry.substr(0, 40));
      CheckRejected(
          R"({"type":"complete","script_stop":"completed","store_writes":{)" +
          entry + "}}\n");
    }
  }
  SUBCASE("Store total includes existing entries") {
    CheckRejected(std::string{kComplete}, false, FullStore());
  }
  SUBCASE("Store count includes existing entries") {
    std::map<std::string, std::string> initial;
    for (unsigned n = 0; n < 1024; ++n) initial.emplace(std::to_string(n), "0");
    CheckRejected(std::string{kComplete}, false, std::move(initial));
  }
  SUBCASE("trailing partial frame") {
    CheckRejected(std::string{kComplete} + "{");
  }
  SUBCASE("unknown output channel") {
    CheckRejected(R"({"type":"output","channel":"unknown","text":"hello"})"
                  "\n" +
                  CallFrame(1, "later") + std::string{kComplete});
  }
  SUBCASE("output after completion") {
    CheckRejected(std::string{kComplete} +
                  R"({"type":"output","channel":"text","text":"late"})"
                  "\n");
  }
  SUBCASE("missing stop") { CheckRejected("{\"type\":\"complete\"}\n"); }
  SUBCASE("duplicate field") {
    CheckRejected(
        R"({"type":"complete","script_stop":"completed","script_stop":"completed"})"
        "\n");
  }
  SUBCASE("late discovery") {
    CheckRejected(
        std::string{kComplete} +
        R"({"type":"discover","request_id":1,"action":"search_tools"})"
        "\n");
  }
  SUBCASE("reserved stops") {
    for (std::string_view stop :
         {"timed_out", "call_limit_exceeded", "output_limit", "stalled",
          "worker_failed", "unknown"}) {
      CAPTURE(stop);
      CheckRejected(R"({"type":"complete","script_stop":")" +
                    std::string{stop} + "\"}\n");
    }
  }
  SUBCASE("claimed interruption") {
    CheckRejected(R"({"type":"complete","script_stop":"aborted"})"
                  "\n");
  }
}

TEST_CASE("Codemode Worker output must fit the advertised limits") {
  ToolHarness h{{.codemode = {.worker_max_output_chars = 4U,
                              .worker_max_output_items = 2U}}};
  UseScriptedWorker(h);
  constexpr std::string_view output =
      R"({"type":"output","channel":"text","text":"ab"})"
      "\n";
  SUBCASE("too many items") {
    h.Write("frames", std::string{output} + std::string{output} +
                          R"({"type":"output","channel":"text","text":""})"
                          "\n" +
                          CallFrame(1, "later") + std::string{kComplete});
  }
  SUBCASE("return value exceeds remaining bytes") {
    h.Write(
        "frames",
        std::string{output} +
            R"({"type":"complete","script_stop":"completed","return_value":"abc","store_writes":{"ok":"1"}})"
            "\n");
  }
  const auto result = h.Code("return 1", "script", 5000U);
  CHECK(ToolDetails(result).GetString("script_stop") == "worker_failed");
  CHECK_FALSE(std::filesystem::exists(h.Path("later")));
  CHECK(result.codemode_store_writes.empty());
}

TEST_CASE("Codemode Worker applies Store deletions before checking the total") {
  ToolHarness h;
  h.Write(
      "frames",
      R"({"type":"complete","script_stop":"completed","store_writes":{"ok":"null","a":null}})"
      "\n");
  UseScriptedWorker(h);
  const auto result = h.Call("codemode", MakeCodeArgs("return 1"), "script",
                             {.codemode_store = FullStore()});
  REQUIRE(result.success);
  REQUIRE(result.codemode_store_writes.size() == 2U);
  CHECK_FALSE(result.codemode_store_writes.at("a").has_value());
  CHECK(result.codemode_store_writes.at("ok") == "null");
}

TEST_CASE("Codemode reaps a Worker that stays alive after completion") {
  using namespace std::chrono_literals;
  ToolHarness h;
  h.Write("frames", kComplete);
  UseScriptedWorker(h, true);
  const auto start = std::chrono::steady_clock::now();
  const auto result = h.Code("return 1");
  CHECK(result.success);
  CHECK(result.codemode_store_writes.contains("ok"));
  CHECK(std::chrono::steady_clock::now() - start < 2s);
}

TEST_CASE("Codemode Worker rejects queued work on the first invalid request") {
  using namespace std::chrono_literals;
  ToolHarness h{{.codemode = {.max_concurrent_nested_calls = 1U}}};
  bool started = false;
  h.Register(MakeDelayedTool(h.loop, "slow", 10s, "done", true, false,
                             [&](const auto&) { started = true; }));
  h.Write(
      "frames",
      R"({"type":"tool_call","call_id":1,"name":"slow","arguments_json":"{}"})"
      "\n" +
          CallFrame(2, "later") + CallFrame(2, "later") +
          std::string{kComplete});
  UseScriptedWorker(h);
  const auto result = h.Code("return 1", "script", 5000U);
  CHECK(started);
  CHECK(ToolDetails(result).GetString("script_stop") == "worker_failed");
  CHECK_FALSE(std::filesystem::exists(h.Path("later")));
  CHECK(result.codemode_store_writes.empty());
}

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PIKE_TEST_WORKER_ASAN 1
#endif
#endif
#if (defined(__x86_64__) || defined(__aarch64__)) && \
    !defined(__SANITIZE_ADDRESS__) && !defined(PIKE_TEST_WORKER_ASAN)
TEST_CASE("Codemode Worker refuses to run when filter installation fails") {
  ToolHarness h;
  pike::tools::SetWorkerCommandForTests(
      h.pipeline, {TestLauncherBin(), "--deny-pr-set-seccomp", PikeBin(),
                   std::string{pike::tools::kInternalCodemodeWorkerFlag}});
  const auto result =
      h.Code("await tools.write({path: 'effect', content: 'ran'});");
  CHECK_FALSE(result.success);
  CHECK(ToolDetails(result).GetString("script_stop") == "worker_failed");
  CHECK_FALSE(std::filesystem::exists(h.Path("effect")));
}
#endif

TEST_CASE("Codemode Worker validates Script Store changes before mutation") {
  ToolHarness h;
  const auto result = h.Code(R"JS(
    store('valid', 1);
    for (const [key, value] of [['', 2], ['a\nb', 2], ['_overflow', 2],
                              ['valid', 9007199254740992], ['valid', Infinity],
                              ['valid', {bad: undefined}], ['valid', [NaN]],
                              ['valid', {bad: () => 1}], ['valid', [Symbol('x')]],
                              ['valid', Array(1)]]) {
      try { store(key, value); } catch (error) { continue; }
      throw new Error('invalid mutation succeeded');
    }
    store('null', null);
  )JS");
  REQUIRE(result.success);
  CHECK(result.codemode_store_writes.size() == 2U);
  CHECK(result.codemode_store_writes.at("valid") == "1");
  CHECK(result.codemode_store_writes.at("null") == "null");
}

TEST_CASE("Codemode Worker preserves exact JSON numbers and quoted text") {
  ToolHarness h;
  const auto result = h.Code(R"JS(
    const values = [0.1, 1e-7, 5e-324, 9007199254740991, 'a\"1e-324'];
    store('values', values);
  )JS");
  REQUIRE(result.success);
  REQUIRE(result.codemode_store_writes.contains("values"));
  CHECK(result.codemode_store_writes.at("values") ==
        R"([0.1,1e-7,5e-324,9007199254740991,"a\"1e-324"])");
}

TEST_CASE("Codemode Worker request ordering agrees with the message history") {
  using namespace pike::test::property;
  using pike::tools::codemode::WorkerMessageLedger;
  // A missing ID represents completion. The model checks the entire accepted
  // prefix for increasing positive IDs and a single terminal message.
  using Message = std::optional<std::uint64_t>;
  const Property<Message> order{
      .generate = [](Rng& rng) -> Message {
        if (rng.Below(8U) == 0U) return std::nullopt;
        return rng.Below(32U);
      },
      .run = [](const std::vector<Message>& messages)
          -> std::optional<std::string> {
        WorkerMessageLedger ledger;
        std::vector<std::uint64_t> ids;
        bool complete = false;
        bool failed = false;
        for (const auto message : messages) {
          const bool accepted =
              message ? ledger.AcceptRequest(*message) : ledger.Complete();
          if (message) ids.push_back(*message);
          const bool valid =
              !failed && !complete && (ids.empty() || ids.front() == 1U) &&
              std::adjacent_find(ids.begin(), ids.end(),
                                 std::greater_equal<>{}) == ids.end();
          failed = !valid;
          complete = valid && !message;
          if (accepted != valid || ledger.Failed() != failed ||
              ledger.Completed() != complete) {
            return "request or completion disagrees with history";
          }
        }
        return std::nullopt;
      },
      .print =
          [](Message message) {
            return message ? std::to_string(*message) : "complete";
          },
  };
  Check(order);
  CheckExhaustive(order, {0U, 1U, 2U, 3U, std::nullopt});
}
