#include "DelayedOpen.hpp"
#include "HostClient.hpp"
#include "TestUtils.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <chrono>
#include <filesystem>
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
  client.SendRequest("inject", "inject_history", [](json::Writer& w) {
    w.Field("context", "must wait for idle");
  });
  client.SendRequest("stop", "interrupt_run");
  bool queried = false;
  bool rejected_injection = false;
  bool interrupted = false;
  bool cancelled = false;
  const auto replies = client.ReadUntil(
      [&](json::View response) {
        if (response.GetString("type") != "response") return false;
        const auto id = response.GetString("id");
        if (id == "query") queried = response.GetBool("success") == true;
        if (id == "inject")
          rejected_injection = response.GetBool("success") == false;
        if (id == "stop") interrupted = response.GetBool("success") == true;
        if (id == "prompt") {
          cancelled = response.GetString("error_code") == "cancelled";
        }
        return queried && rejected_injection && interrupted && cancelled;
      },
      nullptr, 5s);
  CHECK(queried);
  CHECK(rejected_injection);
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
  (void)host.client.WaitPatch("run_finished");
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

TEST_CASE("Print waits for ordered @file input without losing later prompts") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string path = cli.Root() + "/late.pdf";
  WriteFile(path, "%PDF-1.4\n%%EOF\n");
  WriteFile(cli.Root() + "/turn-0.sse", sse::ChatTurn("first reply"));
  WriteFile(cli.Root() + "/turn-1.sse", sse::ChatTurn("second reply"));
  DelayedOpen lease{path};
  REQUIRE(lease.Hold());
  HostTestClient print{loop};
  REQUIRE(print.SpawnStdio(
      {"-p", "--no-session", "--no-mcp", "--provider", "mock", "--model",
       "mock/mock-a", "@" + path, "first", "second"},
      cli.Env(
          {"PIKE_MOCK_SSE_DIR=" + cli.Root(),
           R"(PIKE_MOCK_MODELS=[{"id":"mock-a","provider":"mock","context_window":128000,"input_modalities":["text","document"]}])"}),
      cli.Root()));
  print.CloseStdin();
  REQUIRE(PumpUntil(loop, [&] { return lease.ReaderWaiting(); }));
  REQUIRE(lease.Release());
  const auto outcome = print.WaitForExit();
  REQUIRE(outcome.has_value());
  CHECK(outcome->exit_code == 0);
  CHECK(print.ReadNextLine() == "second reply");
}

TEST_CASE("Daemon answers other clients during an attachment open") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string path = cli.Root() + "/late.pdf";
  const std::string socket = cli.Root() + "/daemon.sock";
  WriteFile(path, "%PDF-1.4\n%%EOF\n");
  WriteFile(cli.Root() + "/turn-0.sse", sse::ChatTurn("first reply"));
  HostTestClient daemon{loop};
  REQUIRE(daemon.SpawnStdio(
      {"daemon", "start", "--socket", socket, "--no-mcp", "--provider", "mock",
       "--model", "mock/mock-a"},
      cli.Env(
          {"PIKE_MOCK_SSE_DIR=" + cli.Root(),
           R"(PIKE_MOCK_MODELS=[{"id":"mock-a","provider":"mock","context_window":128000,"input_modalities":["text","document"]}])"}),
      cli.Root()));
  REQUIRE(PumpUntil(loop, [&] {
    std::error_code ec;
    return std::filesystem::exists(socket, ec);
  }));
  HostTestClient worker{loop};
  REQUIRE(worker.ConnectUnix(socket));
  DelayedOpen lease{path};
  REQUIRE(lease.Hold());
  json::Writer request;
  request.BeginObject();
  request.Field("id", "run");
  request.Field("type", "daemon_run");
  request.Field("prompt", "open this");
  request.BeginArray("attachments");
  request.BeginObject();
  request.Field("path", path);
  request.EndObject();
  request.EndArray();
  request.EndObject();
  worker.SendLine(request.Finish());
  REQUIRE(PumpUntil(loop, [&] { return lease.ReaderWaiting(); }));
  HostTestClient query{loop};
  REQUIRE(query.ConnectUnix(socket));
  query.SendLine(R"({"type":"daemon_ping","id":"ping"})");
  REQUIRE(
      ParseJson(query.WaitResponse("ping", nullptr, 5s)).GetBool("success") ==
      true);
  REQUIRE(lease.Release());
  REQUIRE(ParseJson(worker.WaitResponse("run")).GetBool("success") == true);
  HostTestClient stop{loop};
  REQUIRE(stop.ConnectUnix(socket));
  stop.SendLine(R"({"type":"daemon_shutdown","id":"stop"})");
  REQUIRE(ParseJson(stop.WaitResponse("stop")).GetBool("success") == true);
  REQUIRE(daemon.WaitForExit().has_value());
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
