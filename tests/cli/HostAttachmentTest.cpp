#include "DelayedOpen.hpp"
#include "HostClient.hpp"
#include "TestUtils.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

struct HostWithMedia {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient client{loop};
  std::string path{cli.Root() + "/late.pdf"};

  HostWithMedia() {
    WriteFile(cli.Root() + "/turn-0.sse", sse::ChatTurn("first"));
    WriteFile(cli.Root() + "/turn-1.sse", sse::ChatTurn("second"));
    WriteFile(cli.Root() + "/turn-2.sse", sse::ChatTurn("third"));
    const auto env = cli.Env({
        "PIKE_MOCK_SSE_DIR=" + cli.Root(),
        "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
        "\"context_window\":128000,\"input_modalities\":[\"text\",\"document\"]"
        "}]",
    });
    REQUIRE(client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                               "--provider", "mock", "--model", "mock/mock-a"},
                              env, cli.Root()));
    client.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", pike::cli::kHostProtocolVersion);
    });
    REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);

    WriteFile(path, "%PDF-1.4\n%%EOF\n");
  }
  void Submit(std::string_view id, std::vector<std::string> files) {
    client.SendRequest(id, "submit_prompt", [&](json::Writer& w) {
      w.Field("prompt", id);
      w.BeginArray("attachments");
      for (const auto& file : files) {
        w.BeginObject();
        w.Field("path", file);
        w.EndObject();
      }
      w.EndArray();
    });
  }
};

TEST_CASE(
    "Host answers queries and interrupts while an attachment open waits") {
  HostWithMedia host;
  auto& client = host.client;
  DelayedOpen lease{host.path};
  REQUIRE(lease.Hold());
  host.Submit("prompt", {host.path});
  REQUIRE(PumpUntil(host.loop, [&] { return lease.ReaderWaiting(); }));
  client.SendRequest("query", "get_session_stats");
  client.SendRequest("stop", "interrupt_run");
  bool queried = false;
  bool interrupted = false;
  bool cancelled = false;
  const auto replies = client.ReadUntil(
      [&](json::View response) {
        if (response.GetString("type") != "response") return false;
        const auto id = response.GetString("id");
        if (id == "query") queried = response.GetBool("success") == true;
        if (id == "stop") interrupted = response.GetBool("success") == true;
        if (id == "prompt") {
          cancelled = response.GetString("error_code") == "cancelled";
        }
        return queried && interrupted && cancelled;
      },
      nullptr, 5s);
  CHECK(queried);
  CHECK(interrupted);
  CHECK(cancelled);
  CHECK(replies.has_value());
  host.Submit("next", {});
  REQUIRE(ParseJson(client.WaitResponse("next")).GetBool("success") == true);
  REQUIRE(lease.Release());
  (void)client.WaitPatch("run_finished");
  client.SendRequest("history", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snapshot =
      JsonPath(ParseJson(client.WaitResponse("history")), "data", "snapshot");
  for (const auto& rec : RequireArray(snapshot, "records")) {
    if (rec.GetString("type") == "user") CHECK(rec.GetString("text") == "next");
  }
  client.Close();
}

TEST_CASE(
    "Host admits prompts and attachments in submission order across a delayed "
    "open") {
  HostWithMedia host;
  const std::string second = host.cli.Root() + "/second.pdf";
  WriteFile(second, "%PDF-1.4\nsecond\n%%EOF\n");
  DelayedOpen lease{host.path};
  REQUIRE(lease.Hold());
  host.Submit("one", {host.path, second, host.path});
  REQUIRE(PumpUntil(host.loop, [&] { return lease.ReaderWaiting(); }));
  host.Submit("two", {});
  host.Submit("three", {second});
  host.client.SendRequest("query", "get_session_stats");
  std::vector<std::string> before;
  REQUIRE(ParseJson(host.client.WaitResponse("query", &before))
              .GetBool("success") == true);
  for (const auto& line : before) {
    const auto message = ParseJson(line);
    if (message.GetString("type") == "response") {
      CHECK(message.GetString("id") == "query");
    }
  }
  REQUIRE(lease.Release());
  for (const auto* id : {"one", "two", "three"}) {
    REQUIRE(ParseJson(host.client.WaitResponse(id)).GetBool("success") == true);
  }
  host.client.SendRequest("history", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snapshot = JsonPath(ParseJson(host.client.WaitResponse("history")),
                                 "data", "snapshot");
  std::vector<std::string> prompts;
  for (const auto& record : RequireArray(snapshot, "records")) {
    if (record.GetString("type") != "user") continue;
    prompts.emplace_back(record.GetString("text").value_or(""));
    if (prompts.size() == 1) {
      const auto media = RequireArray(record, "attachments");
      REQUIRE(media.size() == 2U);
      CHECK(media[0].GetString("filename") == "late.pdf");
      CHECK(media[1].GetString("filename") == "second.pdf");
    }
  }
  CHECK(prompts == std::vector<std::string>{"one", "two", "three"});
  host.client.Close();
}

TEST_CASE("Generate deadline expires while an attachment open waits") {
  TempDir tmp;
  const std::string path = tmp.Path() + "/late.pdf";
  WriteFile(path, "%PDF-1.4\n%%EOF\n");
  DelayedOpen lease{path};
  REQUIRE(lease.Hold());
  EventLoop loop;
  std::optional<Result<pike::cli::GenerateTextResponse>> result;
  const auto task =
      StartTask(loop,
                pike::cli::RunGenerateTextCoroutine(
                    loop, {.prompt = "read this",
                           .attachments = {{.path = path}},
                           .timeout_ms = 1000U}),
                [&](auto response) { result.emplace(std::move(response)); });
  REQUIRE(task.op != 0U);
  REQUIRE(PumpUntil(loop, [&] { return lease.ReaderWaiting(); }));
  REQUIRE(PumpUntil(loop, [&] { return result.has_value(); }));
  REQUIRE_FALSE(*result);
  CHECK(result->error().code == ErrorCode::kTimeout);
  REQUIRE(lease.Release());
}
}  // namespace
