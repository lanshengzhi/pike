#include "LoopbackHttpServer.hpp"
#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/support/EventLoop.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::HelloFixturePath;
using pike::test::ReadFile;
using pike::test::RunPike;
using pike::test::RunPikeWithStreams;
using pike::test::RunResult;
using pike::test::RunStreamOptions;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::WriteFile;

std::string PrintE2eJsonEscape(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (c == '"') {
      out += "\\\"";
    } else if (c == '\\') {
      out += "\\\\";
    } else if (c == '\n') {
      out += "\\n";
    } else {
      out += c;
    }
  }
  return out;
}

struct ScriptedToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};
};

std::string MakeTurnSse(const std::string& text,
                        const std::vector<ScriptedToolCall>& calls,
                        const std::string& finish_reason) {
  std::string sse =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\",\"created\":"
      "1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"role\":\"assistant\",\"content\":null},\"finish_reason\":null}]}\n\n";
  if (!text.empty()) {
    sse +=
        "data: {\"id\":\"c0\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"content\":\"" +
        PrintE2eJsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    sse +=
        "data: {\"id\":\"c0\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"tool_calls\":[{\"index\":" +
        std::to_string(i) + ",\"id\":\"" + calls[i].id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + calls[i].name +
        "\",\"arguments\":\"" + PrintE2eJsonEscape(calls[i].arguments) +
        "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse +=
      "data: [DONE]\n\ndata: {\"id\":\"c0\",\"choices\":[{\"index\":0,"
      "\"delta\":{},\"finish_reason\":\"" +
      finish_reason + "\"}]}\n\n";
  return sse;
}

std::optional<glz::generic> ReadJsonFile(const std::string& path) {
  glz::generic doc{};
  if (glz::read_json(doc, ReadFile(path))) {
    return std::nullopt;
  }
  return doc;
}

std::vector<glz::generic_u64> ParseJsonEvents(const std::string& text) {
  std::vector<glz::generic_u64> docs;
  for (std::size_t pos = 0; pos < text.size();) {
    const std::size_t nl = text.find('\n', pos);
    const std::string line =
        nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (!line.empty()) {
      glz::generic_u64 d{};
      REQUIRE(!glz::read_json(d, line));
      docs.push_back(std::move(d));
    }
  }
  return docs;
}

}  // namespace

TEST_CASE(
    "Print mode E2E: explicit and implicit prompts return the assistant "
    "reply") {
  for (const auto& args : {std::vector<std::string>{"-p", "say hello"},
                           std::vector<std::string>{"say hello"}}) {
    const auto result = RunPike(
        args, {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
    CHECK(result.stderr_text.empty());
  }
}

TEST_CASE("Print mode E2E: the built-in mock produces an assistant message") {
  const auto result =
      RunPike({"--mode", "json", "--no-session", "hi"}, {"PIKE_PROVIDER=mock"});
  CHECK(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  const auto events = ParseJsonEvents(result.stdout_text);
  CHECK(std::ranges::any_of(events, [](const auto& event) {
    if (event["type"].get_string() != "message_update") return false;
    const auto& update = event["assistantMessageEvent"];
    return update["type"].get_string() == "text_delta" &&
           !update["delta"].get_string().empty();
  }));
}

TEST_CASE(
    "Print mode E2E: invalid prompts and invocation options fail before "
    "inference") {
  const std::vector<std::string> mock{"PIKE_PROVIDER=mock"};
  const auto invalid = [](const RunResult& result) {
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK_FALSE(result.stderr_text.empty());
  };

  SUBCASE("requires non-whitespace input when print mode is explicit") {
    invalid(RunPike({"-p"}, mock));
    invalid(RunPike({"-p", " \n\t "}, mock));
    invalid(RunPike({"-p", ""}, mock, {}, " \n\t "));
    const auto missing = RunPike({"-p", "--session", "s-missing"}, mock);
    invalid(missing);
    CHECK(missing.stderr_text.find("Error[NotFound]") == std::string::npos);
  }

  SUBCASE("rejects an unknown provider and invalid retry configuration") {
    invalid(RunPike({"-p", "hi"}, {"PIKE_PROVIDER=bogus"}));
    invalid(RunPike({"-p", "hi"},
                    {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"}));
  }

  SUBCASE("validates session flags before opening prompt files") {
    const std::string missing = "/nonexistent/pike-e2e-file";
    const auto fork = RunPike(
        {"-p", "--fork", "a", "--session", "b", "@" + missing, "go"}, mock);
    invalid(fork);
    CHECK(fork.stderr_text.find("--fork") != std::string::npos);
    CHECK(fork.stderr_text.find(missing) == std::string::npos);
    const auto resume = RunPike({"-p", "--resume", "@" + missing, "go"}, mock);
    invalid(resume);
    CHECK(resume.stderr_text.find("--resume") != std::string::npos);
    CHECK(resume.stderr_text.find(missing) == std::string::npos);
  }

  SUBCASE("requires readable prompt files before opening the session") {
    const std::string missing = "/nonexistent/pike-e2e-file";
    const auto with_file = RunPike({"-p", "@" + missing, "go"}, mock);
    invalid(with_file);
    CHECK(with_file.stderr_text.find(missing) != std::string::npos);
    const auto with_session =
        RunPike({"-p", "--session", "s-missing", "@" + missing, "go"}, mock);
    invalid(with_session);
    CHECK(with_session.stderr_text.find(missing) != std::string::npos);
    CHECK(with_session.stderr_text.find("Error[NotFound]") ==
          std::string::npos);
  }

  SUBCASE("a non-interactive session needs a prompt and an existing session") {
    const auto blank = RunPike({"--session", "s-missing", " \t "}, mock);
    invalid(blank);
    CHECK(blank.stderr_text.find("Error[NotFound]") == std::string::npos);
    const auto absent = RunPike({"--session", "s-missing", "hello"}, mock);
    invalid(absent);
    CHECK(absent.stderr_text.find("Error[NotFound]") != std::string::npos);
  }
}

TEST_CASE("Print mode E2E: failed and Aborted runs keep stdout empty") {
  const auto failed = [](const RunResult& result) {
    CHECK(result.exit_code == 1);
    CHECK(result.stdout_text.empty());
    CHECK_FALSE(result.stderr_text.empty());
  };

  SUBCASE("reports a typed inference error") {
    const auto result =
        RunPike({"-p", "fail"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock limit",
                 "PIKE_RECOVERY_MAX_RETRIES=0"});
    failed(result);
    CHECK(result.stderr_text.find("Error[RateLimited]") != std::string::npos);
  }

  SUBCASE("reports that an error followed partial model output") {
    const auto result =
        RunPike({"-p", "fail"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_ERROR=UpstreamServerError:mock 500"});
    failed(result);
    CHECK(result.stderr_text.find("partial_output=true") != std::string::npos);
  }

  SUBCASE("reports the scripted Interrupt detail on stderr") {
    const auto result =
        RunPike({"-p", "abort"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:mock aborted",
                 "PIKE_RECOVERY_MAX_RETRIES=0"});
    failed(result);
    CHECK(result.stderr_text.find("mock aborted") != std::string::npos);
  }
}

TEST_CASE(
    "Print mode E2E: non-interactive streams exit cleanly with output or "
    "usage") {
  const std::string hello = "Hello, world \xf0\x9f\x8e\x89\n";
  const std::vector<std::string> mock{"PIKE_PROVIDER=mock",
                                      "PIKE_MOCK_SSE=" + HelloFixturePath()};
  const auto check_usage = [](const RunResult& result) {
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text.find("Usage:") != std::string::npos);
    CHECK(result.stderr_text.empty());
  };

  SUBCASE("piped stdin and stdout display usage without a prompt") {
    check_usage(RunPike({}, mock));
  }

  SUBCASE(
      "TTY input and piped output accept a prompt without waiting for stdin") {
    const RunStreamOptions tty_input{.stdin_tty = true};
    const auto prompted = RunPikeWithStreams({"say hello"}, mock, tty_input);
    CHECK(prompted.exit_code == 0);
    CHECK(prompted.stdout_text == hello);
    CHECK(prompted.stderr_text.empty());
    check_usage(RunPikeWithStreams({}, mock, tty_input));
    CHECK(RunPikeWithStreams({"-p"}, mock, tty_input).exit_code == 2);
  }

  SUBCASE("piped input and TTY output prepend stdin to the prompt") {
    TempDir capture;
    auto env = mock;
    env.push_back("PIKE_MOCK_CAPTURE_DIR=" + capture.Path());
    RunStreamOptions tty_output;
    tty_output.stdout_tty = true;
    tty_output.stdin_text = "piped line\n";
    const auto prompted = RunPikeWithStreams({"summarize"}, env, tty_output);
    CHECK(prompted.exit_code == 0);
    CHECK(prompted.stdout_text == hello);
    CHECK(prompted.stderr_text.empty());
    const auto req = ReadJsonFile(capture.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    CHECK((*req)["messages"].get_array().front()["content"].get_string() ==
          "piped line\nsummarize");
    check_usage(RunPikeWithStreams({}, mock, {.stdout_tty = true}));
  }
}

TEST_CASE(
    "Print input: prompt files and stdin are included and only the final reply "
    "is printed") {
  pike::test::E2eWorkspace fx;
  const std::string f1 = fx.workspace.Path() + "/one.txt";
  const std::string f2 = fx.workspace.Path() + "/two.txt";
  WriteFile(f1, "one body\n");
  WriteFile(f2, "two body\n");

  // Multi-prompt + @files + piped stdin: only final answer printed.
  WriteFile(fx.scripts.Path() + "/turn-0.sse",
            MakeTurnSse("first ans", {}, "stop"));
  WriteFile(fx.scripts.Path() + "/turn-1.sse",
            MakeTurnSse("second ans", {}, "stop"));
  const RunResult multi = RunPikeWithStreams(
      {"-p", "@one.txt", "@two.txt", "first prompt", "--", "second prompt"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
      {.cwd = fx.workspace.Path(), .stdin_text = "piped ctx\n"});
  CHECK(multi.exit_code == 0);
  CHECK(multi.stdout_text == "second ans\n");
  const auto r0 = ReadJsonFile(fx.captures.Path() + "/request-0.json");
  const auto r1 = ReadJsonFile(fx.captures.Path() + "/request-1.json");
  REQUIRE(r0.has_value());
  REQUIRE(r1.has_value());
  CHECK((*r0)["messages"].get_array()[0]["content"].get_string() ==
        "piped ctx\n<file name=\"one.txt\">\none body\n</file>\n"
        "<file name=\"two.txt\">\ntwo body\n</file>\nfirst prompt");
  const auto& second_turn = (*r1)["messages"].get_array();
  REQUIRE(second_turn.size() == 3);
  CHECK(second_turn.front()["content"].get_string() ==
        (*r0)["messages"].get_array().front()["content"].get_string());
  CHECK(second_turn[1]["role"].get_string() == "assistant");
  CHECK(second_turn[1]["content"].get_string() == "first ans");
  CHECK(second_turn.back()["role"].get_string() == "user");
  CHECK(second_turn.back()["content"].get_string() == "second prompt");
}

TEST_CASE(
    "Print mode E2E: a length-truncated answer is printed and exits with an "
    "error") {
  TempDir workspace;
  TempDir len_sse;
  WriteFile(len_sse.Path() + "/turn-0.sse",
            MakeTurnSse("partial ans", {}, "length"));
  const RunResult trunc =
      RunPike({"-p", "truncate"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + len_sse.Path()},
              workspace.Path());
  CHECK(trunc.exit_code == 1);
  CHECK(trunc.stdout_text == "partial ans\n");
  CHECK_FALSE(trunc.stderr_text.empty());
}

TEST_CASE(
    "Print mode E2E: multi-turn read/edit/bash loop and --tools / AI_AGENT "
    "env") {
  pike::test::E2eWorkspace fx;
  WriteFile(fx.workspace.Path() + "/note.txt", "hello pike\n");
  WriteFile(fx.scripts.Path() + "/turn-0.sse",
            MakeTurnSse("Reading. ",
                        {{.id = "c_rd",
                          .name = "read",
                          .arguments = R"({"path":"note.txt"})"}},
                        "tool_calls"));
  WriteFile(
      fx.scripts.Path() + "/turn-1.sse",
      MakeTurnSse(
          "Editing. ",
          {{.id = "c_ed",
            .name = "edit",
            .arguments =
                R"({"path":"note.txt","edits":[{"old_text":"hello pike","new_text":"hello world"}]})"}},
          "tool_calls"));
  WriteFile(
      fx.scripts.Path() + "/turn-2.sse",
      MakeTurnSse(
          "Verifying. ",
          {{.id = "c_sh",
            .name = "bash",
            .arguments =
                R"({"command":"grep -q 'hello world' note.txt && printf '%s|%s' \"$AI_AGENT\" \"$PIKE_CODING_AGENT\""})"}},
          "tool_calls"));
  WriteFile(fx.scripts.Path() + "/turn-3.sse",
            MakeTurnSse("Note fixed.", {}, "stop"));

  const RunResult res =
      RunPike({"--mode", "json", "--no-session", "--no-mcp", "--tools",
               "+grep,-write", "fix note.txt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
              fx.workspace.Path());
  CHECK(res.exit_code == 0);
  const auto events = ParseJsonEvents(res.stdout_text);
  std::vector<std::string> completed_tools;
  for (const auto& event : events) {
    if (event["type"].get_string() == "tool_execution_end") {
      CHECK_FALSE(event["isError"].get_boolean());
      completed_tools.push_back(event["toolCallId"].get_string());
    }
  }
  CHECK(completed_tools == std::vector<std::string>{"c_rd", "c_ed", "c_sh"});
  CHECK(res.stderr_text.empty());
  CHECK(ReadFile(fx.workspace.Path() + "/note.txt") == "hello world\n");

  const auto r0 = ReadJsonFile(fx.captures.Path() + "/request-0.json");
  const auto r3 = ReadJsonFile(fx.captures.Path() + "/request-3.json");
  REQUIRE(r0.has_value());
  REQUIRE(r3.has_value());
  std::vector<std::string> tools;
  for (const auto& t : (*r0)["tools"].get_array()) {
    tools.push_back(t.get_string());
  }
  const auto has_tool = [&](std::string_view name) {
    return std::ranges::find(tools, name) != tools.end();
  };
  CHECK(has_tool("grep"));
  CHECK_FALSE(has_tool("write"));
  CHECK(has_tool("read"));
  CHECK(has_tool("edit"));
  CHECK(has_tool("bash"));
  const auto& msgs3 = (*r3)["messages"].get_array();
  REQUIRE(msgs3.size() == 7);
  CHECK(msgs3[2]["content"].get_string().find("hello pike") !=
        std::string::npos);
  CHECK(msgs3[6]["content"].get_string() == "pike|true");
  CHECK(std::ranges::any_of(events, [](const auto& event) {
    if (event["type"].get_string() != "message_update") return false;
    const auto& update = event["assistantMessageEvent"];
    return update["type"].get_string() == "text_delta" &&
           update["delta"].get_string() == "Note fixed.";
  }));
}

TEST_CASE(
    "Print mode E2E: MCP stdio, bad config, Streamable-HTTP, and OAuth "
    "refresh") {
  SUBCASE("stdio server executes the announced tool") {
    pike::test::E2eWorkspace fx;
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(cfg,
              std::string{R"({"mcp_servers":{"demo":{"command":")"} +
                  PrintE2eJsonEscape(PIKE_FAKE_MCP_SERVER_BIN) +
                  R"(","args":["normal"],"exposure":"direct","timeout":5}}})");
    WriteFile(fx.scripts.Path() + "/turn-0.sse",
              MakeTurnSse("",
                          {{.id = "c_mcp",
                            .name = "mcp__demo__echo",
                            .arguments = R"({"text":"hello mcp"})"}},
                          "tool_calls"));
    WriteFile(fx.scripts.Path() + "/turn-1.sse",
              MakeTurnSse("MCP replied.", {}, "stop"));

    const RunResult ok =
        RunPike({"-p", "use mcp"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path(),
                 "PIKE_MCP_CONFIG=" + cfg},
                fx.workspace.Path());
    CHECK(ok.exit_code == 0);
    CHECK(ok.stdout_text == "MCP replied.\n");
    const auto r1 = ReadJsonFile(fx.captures.Path() + "/request-1.json");
    REQUIRE(r1.has_value());
    CHECK((*r1)["messages"].get_array()[2]["content"].get_string() ==
          R"({"name":"echo","arguments":{"text":"hello mcp"}})");
  }

  SUBCASE("invalid stdio configuration fails before inference") {
    pike::test::E2eWorkspace fx;
    const std::string bad_cfg = fx.sessions.Path() + "/bad.json";
    WriteFile(
        bad_cfg,
        R"({"mcp_servers":{"broken":{"command":"/nonexistent/pike-mcp"}}})");
    const RunResult bad = RunPike(
        {"-p", "hi"}, {"PIKE_PROVIDER=mock", "PIKE_MCP_CONFIG=" + bad_cfg},
        fx.workspace.Path());
    CHECK(bad.exit_code == 2);
    CHECK(bad.stderr_text.find("broken") != std::string::npos);
  }

  SUBCASE("Streamable-HTTP server and expired OAuth token refresh") {
    pike::test::E2eWorkspace fx;
    pike::EventLoop loop;
    pike::testing::FakeMcpHttpServer server{
        loop, {.bearer_token = "fixture-new-access", .require_bearer = true}};
    pike::testing::FakeOAuthTokenServer oauth{
        loop, {.access_token = "fixture-new-access"}};
    REQUIRE(server.ok());
    REQUIRE(oauth.ok());
    oauth.SetExpectedRefreshToken("fixture-old-refresh");
    const std::string creds = fx.sessions.Path() + "/credentials.json";
    REQUIRE(pike::testing::WriteSeededCredentialStore(
        creds, server.McpUrl(), "fixture-expired-access", "fixture-old-refresh",
        1000, "e2e-client"));
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(
        cfg,
        std::string{R"({"mcp_servers":{"demo":{"type":"http","url":")"} +
            server.McpUrl() +
            R"(","exposure":"direct","timeout":5,"oauth":{"client_id":"e2e-client",)" +
            R"("authorization_endpoint":")" + oauth.AuthorizationEndpoint() +
            R"(","token_endpoint":")" + oauth.TokenEndpoint() +
            R"(","scope":"tools.read"}}}})");
    WriteFile(fx.scripts.Path() + "/turn-0.sse",
              MakeTurnSse("",
                          {{.id = "c_ref",
                            .name = "mcp__demo__echo",
                            .arguments = R"({"text":"after refresh"})"}},
                          "tool_calls"));
    WriteFile(fx.scripts.Path() + "/turn-1.sse",
              MakeTurnSse("Refreshed.", {}, "stop"));

    const auto call = [&](const std::string& capture) {
      const auto result = pike::test::RunPikeOnLoop(
          loop, {"-p", "--no-session", "call http mcp"},
          {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
           "PIKE_MOCK_CAPTURE_DIR=" + capture, "PIKE_MCP_CONFIG=" + cfg,
           "PIKE_MCP_CREDENTIALS=" + creds},
          fx.workspace.Path());
      CHECK(result.exit_code == 0);
      CHECK(result.stdout_text == "Refreshed.\n");
      CHECK(result.stderr_text.empty());
      const auto request = ReadJsonFile(capture + "/request-1.json");
      REQUIRE(request.has_value());
      CHECK((*request)["messages"].get_array().back()["content"].get_string() ==
            R"(echo:{"text":"after refresh"})");
    };

    call(fx.captures.Path());
    REQUIRE(oauth.requests().size() == 1);
    CHECK(server.CountRpcMethod("tools/call") == 1);
    oauth.FailWith(400, "invalid_grant");
    TempDir next_capture;
    call(next_capture.Path());
    CHECK(oauth.requests().size() == 1);
    CHECK(server.CountRpcMethod("tools/call") == 2);
  }
}

TEST_CASE(
    "Print mode E2E: Project Trust, Context Files, Skills, Templates, and CLI "
    "overrides") {
  TempDir root;
  const std::string agent = root.Path() + "/agent";
  const std::string ws = root.Path() + "/ws";
  REQUIRE(TryWriteFileWithParents(ws + "/AGENTS.md", "WS_CTX"));
  REQUIRE(
      TryWriteFileWithParents(ws + "/.pike/APPEND_SYSTEM.md", "PROJ_APPEND"));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/skills/proj-s/SKILL.md",
                                  "---\ndescription: P\n---\nBody."));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/prompts/hello.md",
                                  "TMPL:$1:${2:-def}"));
  REQUIRE(TryWriteFileWithParents(agent + "/skills/user-s/SKILL.md",
                                  "---\ndescription: U\n---\nUBody."));

  auto run_cap = [&](std::vector<std::string> args, const std::string& cap) {
    std::filesystem::create_directories(cap);
    const RunResult r =
        RunPike(std::move(args),
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + cap, "PIKE_CONFIG_DIR=" + agent,
                 "HOME=" + root.Path() + "/home"},
                ws);
    CHECK(r.exit_code == 0);
    auto doc = ReadJsonFile(cap + "/request-0.json");
    REQUIRE(doc.has_value());
    return *doc;
  };

  SUBCASE("untrusted workspaces retain user resources and Context Files") {
    // 1. Untrusted: AGENTS.md + user skill load; project resources gated off.
    auto u = run_cap({"-p", "/hello world"}, root.Path() + "/c1");
    CHECK(u["system"].get_string().find("WS_CTX") != std::string::npos);
    CHECK(u["system"].get_string().find("user-s") != std::string::npos);
    CHECK(u["system"].get_string().find("PROJ_APPEND") == std::string::npos);
    CHECK(u["messages"].get_array()[0]["content"].get_string() ==
          "/hello world");
  }

  SUBCASE("Project Trust enables project resources and templates") {
    // 2. Trusted via -a: unlocks project append, skill, and template expansion.
    auto t = run_cap({"-p", "-a", "/hello world"}, root.Path() + "/c2");
    CHECK(t["system"].get_string().find("PROJ_APPEND") != std::string::npos);
    CHECK(t["system"].get_string().find("proj-s") != std::string::npos);
    CHECK(t["messages"].get_array()[0]["content"].get_string() ==
          "TMPL:world:def");
  }

  SUBCASE("explicit flags override discovered resources") {
    // 3. Explicit CLI overrides.
    const std::string extra = root.Path() + "/extra.md";
    WriteFile(extra, "EXTRA:$1");
    auto o = run_cap({"-p", "-a", "-nc", "-ns", "-np", "--system-prompt",
                      "CUSTOM_SYS", "--append-system-prompt", "APP1",
                      "--prompt-template", extra, "/extra val"},
                     root.Path() + "/c3");
    CHECK(o["system"].get_string().find("CUSTOM_SYS") != std::string::npos);
    CHECK(o["system"].get_string().find("APP1") != std::string::npos);
    CHECK(o["system"].get_string().find("WS_CTX") == std::string::npos);
    CHECK(o["messages"].get_array()[0]["content"].get_string() == "EXTRA:val");
  }
}

TEST_CASE(
    "Print mode E2E: --mode json emits session header, agent events, and "
    "body-free read details") {
  SUBCASE("persisted runs start with a versioned session header") {
    const RunResult res =
        RunPike({"--mode", "json", "say hello"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(res.exit_code == 0);
    const auto docs = ParseJsonEvents(res.stdout_text);
    REQUIRE(docs.size() >= 7);
    CHECK(docs[0]["type"].get_string() == "session");
    CHECK(docs[0]["version"].as<std::uint64_t>() == 3U);
  }

  SUBCASE(
      "ephemeral runs emit body-free read events without a session header") {
    pike::test::E2eWorkspace fx;
    WriteFile(fx.workspace.Path() + "/hello.txt", "secret-body\nline2\n");
    const std::string png{
        "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR\x00\x00\x00\x02\x00\x00\x00\x02"
        "\x08\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01IDAT\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
        58};
    WriteFile(fx.workspace.Path() + "/dot.png", png);
    // Independent known base64 prefix of the 8-byte PNG signature
    // (\x89PNG\r\n\x1a\n).
    constexpr std::string_view kPngBase64Prefix = "iVBORw0KGgo";

    WriteFile(fx.scripts.Path() + "/turn-0.sse",
              MakeTurnSse("Checking.",
                          {{.id = "tc_txt",
                            .name = "read",
                            .arguments = R"({"path":"hello.txt","limit":1})"},
                           {.id = "tc_img",
                            .name = "read",
                            .arguments = R"({"path":"dot.png"})"}},
                          "tool_calls"));
    WriteFile(fx.scripts.Path() + "/turn-1.sse",
              MakeTurnSse("Done.", {}, "stop"));

    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "read both"},
        {"PIKE_PROVIDER=mock",
         R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
         "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CHECK(res.exit_code == 0);
    const auto docs = ParseJsonEvents(res.stdout_text);
    REQUIRE_FALSE(docs.empty());
    CHECK(docs[0]["type"].get_string() != "session");

    bool saw_start = false, saw_tc_start = false, saw_tc_end = false,
         saw_settled = false;
    int verified_details = 0;
    auto check_det = [&](const std::string& cid, const glz::generic_u64& det) {
      std::string raw;
      REQUIRE(!glz::write_json(det, raw));
      CHECK(raw.find("secret-body") == std::string::npos);
      CHECK(raw.find(kPngBase64Prefix) == std::string::npos);
      if (cid == "tc_txt") {
        CHECK(det["page_stop"].get_string() == "line_limit_reached");
        CHECK(det["next_read"]["offset"].as<std::int64_t>() == 2);
      } else if (cid == "tc_img") {
        CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
      }
      ++verified_details;
    };

    for (const auto& d : docs) {
      const std::string& t = d["type"].get_string();
      saw_start = saw_start || t == "agent_start";
      saw_settled = saw_settled || t == "agent_settled";
      if (t == "message_update") {
        const auto& at = d["assistantMessageEvent"]["type"].get_string();
        saw_tc_start = saw_tc_start || at == "toolcall_start";
        saw_tc_end = saw_tc_end || at == "toolcall_end";
      } else if (t == "tool_execution_end") {
        check_det(d["toolCallId"].get_string(), d["result"]["details"]);
      } else if (t == "message_end" &&
                 d["message"]["role"].get_string() == "toolResult") {
        check_det(d["message"]["toolCallId"].get_string(),
                  d["message"]["details"]);
      }
    }
    CHECK(saw_start);
    CHECK(saw_tc_start);
    CHECK(saw_tc_end);
    CHECK(saw_settled);
    CHECK(verified_details == 4);
  }

  SUBCASE("terminal errors report diagnostic detail on stderr") {
    const RunResult err = RunPike(
        {"--no-session", "--mode", "json", "fail"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:json failure",
         "PIKE_RECOVERY_MAX_RETRIES=0"});
    CHECK(err.exit_code == 1);
    CHECK(err.stderr_text.find("json failure") != std::string::npos);
  }
}

TEST_CASE(
    "Print mode E2E: Script Execution runs codemode and honors "
    "--exclude-tools") {
  SUBCASE("executes codemode scripts and returns console output and result") {
    pike::test::E2eWorkspace fx;
    const std::string code_args =
        R"({"code":"console.log('e2e-log'); const n = await Promise.resolve(21); return n * 2;"})";
    WriteFile(fx.scripts.Path() + "/turn-0.sse",
              MakeTurnSse(
                  "Running script.",
                  {{.id = "tc_cm", .name = "codemode", .arguments = code_args}},
                  "tool_calls"));
    WriteFile(fx.scripts.Path() + "/turn-1.sse",
              MakeTurnSse("Script complete.", {}, "stop"));

    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "run codemode"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CAPTURE(res.stderr_text);
    CAPTURE(res.stdout_text);
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());

    const auto docs = ParseJsonEvents(res.stdout_text);
    bool saw_codemode_end = false;
    for (const auto& d : docs) {
      if (d["type"].get_string() == "tool_execution_end" &&
          d["toolCallId"].get_string() == "tc_cm") {
        saw_codemode_end = true;
        CHECK(d["isError"].get_boolean() == false);
        const auto& content = d["result"]["content"].get_array();
        REQUIRE_FALSE(content.empty());
        const std::string& text = content[0]["text"].get_string();
        CHECK(text.find("42") != std::string::npos);
        CHECK(text.find("<console_output>") != std::string::npos);
        CHECK(text.find("e2e-log") != std::string::npos);
        CHECK(d["result"]["details"]["script_stop"].get_string() ==
              "completed");
      }
    }
    CHECK(saw_codemode_end);
  }

  SUBCASE("--exclude-tools codemode removes codemode from declared tools") {
    pike::test::E2eWorkspace fx;
    const RunResult excl =
        RunPike({"--no-session", "--exclude-tools", "codemode", "-p", "hi"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
                fx.workspace.Path());
    CAPTURE(excl.stderr_text);
    CHECK(excl.exit_code == 0);
    const auto req = ReadJsonFile(fx.captures.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    if (req.has_value()) {
      const auto& tools = (*req)["tools"].get_array();
      const bool has_codemode = std::ranges::any_of(
          tools, [](const auto& t) { return t.get_string() == "codemode"; });
      CHECK_FALSE(has_codemode);
    }
  }
}

TEST_CASE(
    "Print mode E2E: --mode json streams body-free Script Execution progress "
    "updates with zero orphan nested tool events") {
  using pike::tools::codemode::CodemodeDetailsWire;
  using pike::tools::codemode::CodemodeProgressWire;

  pike::test::E2eWorkspace fx;
  WriteFile(fx.workspace.Path() + "/secret.txt",
            "SECRET_JSON_STREAM_DISK_BODY");

  std::string code_args;
  (void)glz::write_json(
      glz::obj{
          "code",
          "const a = await tools.read({ path: 'secret.txt' });\n"
          "const b = await tools.bash({ command: 'cat secret.txt' });\n"
          "return 'FINAL_SCRIPT_VALUE:' + a.trim() + ':' + b.output.trim();\n",
      },
      code_args);

  WriteFile(
      fx.scripts.Path() + "/turn-0.sse",
      MakeTurnSse(
          "Running codemode.",
          {{.id = "tc_cm_prog", .name = "codemode", .arguments = code_args}},
          "tool_calls"));
  WriteFile(fx.scripts.Path() + "/turn-1.sse",
            MakeTurnSse("All done.", {}, "stop"));

  const RunResult res =
      RunPike({"--no-session", "--mode", "json", "run nested codemode"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
              fx.workspace.Path());
  CAPTURE(res.stderr_text);
  CAPTURE(res.stdout_text);
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.empty());

  const auto docs = ParseJsonEvents(res.stdout_text);
  std::vector<std::string> started_tools;
  std::vector<std::string> ended_tools;
  std::vector<CodemodeProgressWire> progress_updates;
  std::optional<CodemodeDetailsWire> terminal_details;

  for (const auto& d : docs) {
    const std::string& type = d["type"].get_string();
    if (type == "tool_execution_start") {
      started_tools.push_back(d["toolName"].get_string());
    } else if (type == "tool_execution_update") {
      CHECK(d["toolCallId"].get_string() == "tc_cm_prog");
      CHECK(d["toolName"].get_string() == "codemode");
      const auto& partial = d["partialResult"];
      REQUIRE(partial.is_object());
      REQUIRE(partial["content"].is_array());
      CHECK(partial["content"].get_array().empty());
      std::string det_raw;
      REQUIRE(!glz::write_json(partial["details"], det_raw));
      CHECK(det_raw.find("SECRET_JSON_STREAM_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("FINAL_SCRIPT_VALUE") == std::string::npos);
      CodemodeProgressWire prog{};
      REQUIRE(!glz::read_json(prog, det_raw));
      progress_updates.push_back(std::move(prog));
    } else if (type == "tool_execution_end") {
      ended_tools.push_back(d["toolName"].get_string());
      CHECK(d["toolCallId"].get_string() == "tc_cm_prog");
      CHECK(d["isError"].get_boolean() == false);
      std::string det_raw;
      REQUIRE(!glz::write_json(d["result"]["details"], det_raw));
      CHECK(det_raw.find("SECRET_JSON_STREAM_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("FINAL_SCRIPT_VALUE") == std::string::npos);
      CodemodeDetailsWire det{};
      REQUIRE(!glz::read_json(det, det_raw));
      terminal_details = std::move(det);
    }
  }

  CHECK(started_tools == std::vector<std::string>{"codemode"});
  CHECK(ended_tools == std::vector<std::string>{"codemode"});
  REQUIRE(progress_updates.size() >= 2U);
  if (!progress_updates.empty()) {
    const auto& last = progress_updates.back();
    CHECK(last.nested_calls_total == 2U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_ok == 2U);
    REQUIRE(last.calls.size() == 2U);
    CHECK(last.calls[0].name == "read");
    CHECK(last.calls[1].name == "bash");
  }
  REQUIRE(terminal_details.has_value());
  if (terminal_details.has_value()) {
    CHECK(terminal_details->script_stop == "completed");
    CHECK(terminal_details->nested_calls_total == 2U);
    CHECK(terminal_details->nested_calls_ok == 2U);
    CHECK(terminal_details->budget_used.lines >= 1U);
    REQUIRE(terminal_details->calls.size() == 2U);
    CHECK(terminal_details->calls[0].name == "read");
    CHECK(terminal_details->calls[1].name == "bash");
  }
}

TEST_CASE(
    "Print mode E2E: --mode json emits message_start wire api from "
    "ModelRuntime catalog") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cfg_dir = dir.Path() + "/config";

  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks =
                  {R"({"data":[{"id":"claude-local","context_window":200000}]})"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"event: message_start\n"
                 "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\","
                 "\"type\":\"message\",\"role\":\"assistant\",\"content\":[],"
                 "\"model\":\"claude-local\",\"usage\":{\"input_tokens\":10,"
                 "\"output_tokens\":0}}}\n\n"
                 "event: content_block_start\n"
                 "data: {\"type\":\"content_block_start\",\"index\":0,"
                 "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
                 "event: content_block_delta\n"
                 "data: {\"type\":\"content_block_delta\",\"index\":0,"
                 "\"delta\":{\"type\":\"text_delta\",\"text\":\"wire-ok\"}}\n\n"
                 "event: content_block_stop\n"
                 "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
                 "event: message_delta\n"
                 "data: {\"type\":\"message_delta\",\"delta\":"
                 "{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":"
                 "2}}\n\n"
                 "event: message_stop\n"
                 "data: {\"type\":\"message_stop\"}\n\n"},
        };
      }};
  REQUIRE(server.ok());

  REQUIRE(TryWriteFileWithParents(
      cfg_dir + "/config.json",
      "{\"providers\":{\"local_anth\":{\"protocol\":\"anthropic_messages\","
      "\"base_url\":\"" +
          server.BaseUrl() + "\"}}}"));

  const std::vector<std::string> env = {
      "HOME=" + dir.Path(),
      "PIKE_CONFIG_DIR=" + cfg_dir,
      "PIKE_DATA_DIR=" + dir.Path() + "/data",
      "PIKE_STATE_DIR=" + dir.Path() + "/state",
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  const auto res = pike::test::RunPikeOnLoop(
      loop, {"--mode", "json", "--no-session", "--no-mcp", "hello"}, env,
      dir.Path());
  INFO("stderr=" << res.stderr_text);
  REQUIRE(res.exit_code == 0);
  const auto events = ParseJsonEvents(res.stdout_text);
  const auto it = std::ranges::find_if(events, [](const auto& ev) {
    return ev["type"].get_string() == "message_start" &&
           ev["message"]["role"].get_string() == "assistant";
  });
  REQUIRE(it != events.end());
  CHECK((*it)["message"]["api"].get_string() == "anthropic-messages");
  CHECK((*it)["message"]["provider"].get_string() == "local_anth");
}
