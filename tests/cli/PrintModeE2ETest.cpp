#include "LoopbackHttpServer.hpp"
#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::CreateDirectories;
using pike::test::E2eWorkspace;
using pike::test::HelloFixturePath;
using pike::test::IsolatedCliEnv;
using pike::test::Make2x2Png;
using pike::test::MakeCodeArgs;
using pike::test::MakeFakeProjectMcpJson;
using pike::test::ParseJsonLines;
using pike::test::ReadFile;
using pike::test::ReadJsonFile;
using pike::test::RequireAt;
using pike::test::RequireField;
using pike::test::RunPike;
using pike::test::RunPikeOnLoop;
using pike::test::RunPikeWithStreams;
using pike::test::RunResult;
using pike::test::RunStreamOptions;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::VerifyCodemodeEventStream;
using pike::test::VerifyReadToolDetails;
using pike::test::WriteFile;
using pike::test::sse::ChatTurn;
using pike::test::sse::CodemodeTurn;
using pike::test::sse::JsonResponse;
using pike::test::sse::StreamBuilder;
using pike::test::sse::ToolCallTurn;
using pike::test::sse::WriteTurns;

constexpr std::string_view kHelloOut = "Hello, world \xf0\x9f\x8e\x89\n";

}  // namespace

TEST_CASE(
    "Print mode E2E: explicit and implicit prompts return the assistant "
    "reply") {
  for (const auto& args : {std::vector<std::string>{"-p", "say hello"},
                           std::vector<std::string>{"say hello"}}) {
    CAPTURE(args);
    const auto res = RunPike(
        args, {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(res.exit_code == 0);
    CHECK(res.stdout_text == kHelloOut);
    CHECK(res.stderr_text.empty());
  }
}

TEST_CASE("Print mode E2E: the built-in mock produces an assistant message") {
  const auto res =
      RunPike({"--mode", "json", "--no-session", "hi"}, {"PIKE_PROVIDER=mock"});
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.empty());
  const auto events = ParseJsonLines(res.stdout_text);
  CHECK(std::ranges::any_of(events, [](const auto& ev) {
    if (ev.GetString("type") != "message_update") return false;
    const auto* u = ev.Find("assistantMessageEvent");
    const auto delta = u != nullptr ? u->GetString("delta") : std::nullopt;
    return u != nullptr && u->GetString("type") == "text_delta" &&
           delta.has_value() && !delta->empty();
  }));
}

TEST_CASE(
    "Print mode E2E: invalid prompts and invocation options fail before "
    "inference") {
  const std::vector<std::string> mock{"PIKE_PROVIDER=mock"};
  const std::string missing = "/nonexistent/pike-e2e-file";

  struct InvalidRow {
    const char* name;
    std::vector<std::string> args;
    std::vector<std::string> env;
    std::string stdin_text{};
    std::vector<std::string_view> stderr_has{};
    std::vector<std::string_view> stderr_lacks{};
  };
  const std::array<InvalidRow, 12> rows{{
      {"bare -p", {"-p"}, mock},
      {"whitespace arg", {"-p", " \n\t "}, mock},
      {"whitespace stdin", {"-p", ""}, mock, " \n\t "},
      {"-p missing session without prompt",
       {"-p", "--session", "s-missing"},
       mock,
       {},
       {},
       {"Error[NotFound]"}},
      {"unknown provider", {"-p", "hi"}, {"PIKE_PROVIDER=bogus"}},
      {"negative retries",
       {"-p", "hi"},
       {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"}},
      {"--fork + --session before @file",
       {"-p", "--fork", "a", "--session", "b", "@" + missing, "go"},
       mock,
       {},
       {"--fork"},
       {missing}},
      {"--resume in -p before @file",
       {"-p", "--resume", "@" + missing, "go"},
       mock,
       {},
       {"--resume"},
       {missing}},
      {"missing @file", {"-p", "@" + missing, "go"}, mock, {}, {missing}},
      {"missing @file before session lookup",
       {"-p", "--session", "s-missing", "@" + missing, "go"},
       mock,
       {},
       {missing},
       {"Error[NotFound]"}},
      {"blank prompt with --session",
       {"--session", "s-missing", " \t "},
       mock,
       {},
       {},
       {"Error[NotFound]"}},
      {"non-existent --session with prompt",
       {"--session", "s-missing", "hello"},
       mock,
       {},
       {"Error[NotFound]"}},
  }};
  for (const auto& tc : rows) {
    CAPTURE(tc.name);
    const auto res = RunPike(tc.args, tc.env, {}, tc.stdin_text);
    CHECK(res.exit_code == 2);
    CHECK(res.stdout_text.empty());
    CHECK_FALSE(res.stderr_text.empty());
    for (std::string_view s : tc.stderr_has) {
      CAPTURE(s);
      CHECK(res.stderr_text.find(s) != std::string::npos);
    }
    for (std::string_view s : tc.stderr_lacks) {
      CAPTURE(s);
      CHECK(res.stderr_text.find(s) == std::string::npos);
    }
  }
}

TEST_CASE("Print mode E2E: failed and Aborted runs keep stdout empty") {
  struct FailRow {
    const char* name;
    std::string prompt;
    std::vector<std::string> env;
    std::string_view needle;
  };
  for (const auto& tc : std::array<FailRow, 3>{{
           {"typed error",
            "fail",
            {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock limit",
             "PIKE_RECOVERY_MAX_RETRIES=0"},
            "Error[RateLimited]"},
           {"partial output then error",
            "fail",
            {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
             "PIKE_MOCK_ERROR=UpstreamServerError:mock 500"},
            "partial_output=true"},
           {"scripted interrupt",
            "abort",
            {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:mock aborted",
             "PIKE_RECOVERY_MAX_RETRIES=0"},
            "mock aborted"},
       }}) {
    CAPTURE(tc.name);
    const auto res = RunPike({"-p", tc.prompt}, tc.env);
    CHECK(res.exit_code == 1);
    CHECK(res.stdout_text.empty());
    CHECK_FALSE(res.stderr_text.empty());
    CHECK(res.stderr_text.find(tc.needle) != std::string::npos);
  }
}

TEST_CASE(
    "Print mode E2E: non-interactive streams exit cleanly with output or "
    "usage") {
  const std::vector<std::string> mock{"PIKE_PROVIDER=mock",
                                      "PIKE_MOCK_SSE=" + HelloFixturePath()};
  auto check_usage = [](const RunResult& r) {
    CHECK(r.exit_code == 0);
    CHECK(r.stdout_text.find("Usage:") != std::string::npos);
    CHECK(r.stderr_text.empty());
  };

  SUBCASE("piped stdin and stdout display usage without a prompt") {
    check_usage(RunPike({}, mock));
  }

  SUBCASE(
      "TTY input and piped output accept a prompt without waiting for stdin") {
    const RunStreamOptions tty_in{.stdin_tty = true};
    const auto prompted = RunPikeWithStreams({"say hello"}, mock, tty_in);
    CHECK(prompted.exit_code == 0);
    CHECK(prompted.stdout_text == kHelloOut);
    CHECK(prompted.stderr_text.empty());
    check_usage(RunPikeWithStreams({}, mock, tty_in));
    CHECK(RunPikeWithStreams({"-p"}, mock, tty_in).exit_code == 2);
  }

  SUBCASE("piped input and TTY output prepend stdin to the prompt") {
    TempDir capture;
    auto env = mock;
    env.push_back("PIKE_MOCK_CAPTURE_DIR=" + capture.Path());
    const auto prompted = RunPikeWithStreams(
        {"summarize"}, env, {.stdin_text = "piped line\n", .stdout_tty = true});
    CHECK(prompted.exit_code == 0);
    CHECK(prompted.stdout_text == kHelloOut);
    CHECK(prompted.stderr_text.empty());
    const auto req = ReadJsonFile(capture.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    const auto* msgs = req->GetArray("messages");
    REQUIRE(msgs != nullptr);
    REQUIRE(!msgs->empty());
    CHECK(msgs->front().GetString("content") == "piped line\nsummarize");
    check_usage(RunPikeWithStreams({}, mock, {.stdout_tty = true}));
  }
}

TEST_CASE(
    "Print input: prompt files and stdin are included and only the final reply "
    "is printed") {
  E2eWorkspace fx;
  WriteFile(fx.workspace.Path() + "/one.txt", "one body\n");
  WriteFile(fx.workspace.Path() + "/two.txt", "two body\n");
  WriteTurns(fx.scripts.Path(),
             std::array{ChatTurn("first ans"), ChatTurn("second ans")});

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
  const auto* r0_msgs = r0->GetArray("messages");
  REQUIRE(r0_msgs != nullptr);
  REQUIRE(!r0_msgs->empty());
  CHECK((*r0_msgs)[0].GetString("content") ==
        "piped ctx\n<file name=\"one.txt\">\none body\n</file>\n"
        "<file name=\"two.txt\">\ntwo body\n</file>\nfirst prompt");
  const auto* second_turn = r1->GetArray("messages");
  REQUIRE(second_turn != nullptr);
  REQUIRE(second_turn->size() == 3U);
  CHECK(second_turn->front().GetString("content") ==
        r0_msgs->front().GetString("content"));
  CHECK((*second_turn)[1].GetString("role") == "assistant");
  CHECK((*second_turn)[1].GetString("content") == "first ans");
  CHECK(second_turn->back().GetString("role") == "user");
  CHECK(second_turn->back().GetString("content") == "second prompt");
}

TEST_CASE(
    "Print mode E2E: a length-truncated answer is printed and exits with an "
    "error") {
  TempDir workspace, len_sse;
  WriteFile(len_sse.Path() + "/turn-0.sse",
            ChatTurn("partial ans", {}, "length"));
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
  E2eWorkspace fx;
  WriteFile(fx.workspace.Path() + "/note.txt", "hello pike\n");
  WriteTurns(
      fx.scripts.Path(),
      std::array{
          ToolCallTurn({{.id = "c_rd",
                         .name = "read",
                         .arguments = R"({"path":"note.txt"})"}},
                       "Reading. "),
          ToolCallTurn(
              {{.id = "c_ed",
                .name = "edit",
                .arguments =
                    R"({"path":"note.txt","edits":[{"old_text":"hello pike","new_text":"hello world"}]})"}},
              "Editing. "),
          ToolCallTurn(
              {{.id = "c_sh",
                .name = "bash",
                .arguments =
                    R"({"command":"grep -q 'hello world' note.txt && printf '%s|%s' \"$AI_AGENT\" \"$PIKE_CODING_AGENT\""})"}},
              "Verifying. "),
          ChatTurn("Note fixed."),
      });

  const RunResult res =
      RunPike({"--mode", "json", "--no-session", "--no-mcp", "--tools",
               "+grep,-write", "fix note.txt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
              fx.workspace.Path());
  CHECK(res.exit_code == 0);
  const auto events = ParseJsonLines(res.stdout_text);
  std::vector<std::string> completed_tools;
  for (const auto& ev : events) {
    if (ev.GetString("type") == "tool_execution_end") {
      CHECK(ev.GetBool("isError") == false);
      const auto id = ev.GetString("toolCallId");
      REQUIRE(id.has_value());
      completed_tools.emplace_back(*id);
    }
  }
  CHECK(completed_tools == std::vector<std::string>{"c_rd", "c_ed", "c_sh"});
  CHECK(res.stderr_text.empty());
  CHECK(ReadFile(fx.workspace.Path() + "/note.txt") == "hello world\n");

  const auto r0 = ReadJsonFile(fx.captures.Path() + "/request-0.json");
  const auto r3 = ReadJsonFile(fx.captures.Path() + "/request-3.json");
  REQUIRE(r0.has_value());
  REQUIRE(r3.has_value());
  const auto* r0_tools = r0->GetArray("tools");
  REQUIRE(r0_tools != nullptr);
  std::vector<std::string> tools;
  for (const auto& t : *r0_tools) {
    const auto* s = t.AsString();
    REQUIRE(s != nullptr);
    tools.push_back(*s);
  }
  for (std::string_view expected : {"grep", "read", "edit", "bash"}) {
    CAPTURE(expected);
    CHECK(pike::test::ContainsName(tools, expected));
  }
  CHECK_FALSE(pike::test::ContainsName(tools, "write"));
  const auto* msgs3 = r3->GetArray("messages");
  REQUIRE(msgs3 != nullptr);
  REQUIRE(msgs3->size() == 7U);
  CHECK((*msgs3)[2].GetString("content").value_or("").find("hello pike") !=
        std::string_view::npos);
  CHECK((*msgs3)[6].GetString("content") == "pike|true");
  CHECK(std::ranges::any_of(events, [](const auto& ev) {
    if (ev.GetString("type") != "message_update") return false;
    const auto* u = ev.Find("assistantMessageEvent");
    return u != nullptr && u->GetString("type") == "text_delta" &&
           u->GetString("delta") == "Note fixed.";
  }));
}

TEST_CASE(
    "Print mode E2E: MCP stdio, bad config, Streamable-HTTP, and OAuth "
    "refresh") {
  SUBCASE("stdio server executes the announced tool") {
    E2eWorkspace fx;
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(cfg, MakeFakeProjectMcpJson("demo", "normal", "direct"));
    WriteTurns(fx.scripts.Path(),
               std::array{
                   ToolCallTurn({{.id = "c_mcp",
                                  .name = "mcp__demo__echo",
                                  .arguments = R"({"text":"hello mcp"})"}}),
                   ChatTurn("MCP replied."),
               });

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
    CHECK(RequireAt(RequireField(*r1, "messages"), 2U).GetString("content") ==
          R"({"name":"echo","arguments":{"text":"hello mcp"}})");
  }

  SUBCASE("invalid stdio configuration fails before inference") {
    E2eWorkspace fx;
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
    E2eWorkspace fx;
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
            R"(","exposure":"direct","timeout":5,"oauth":{"client_id":"e2e-client","authorization_endpoint":")" +
            oauth.AuthorizationEndpoint() + R"(","token_endpoint":")" +
            oauth.TokenEndpoint() + R"(","scope":"tools.read"}}}})");
    WriteTurns(fx.scripts.Path(),
               std::array{
                   ToolCallTurn({{.id = "c_ref",
                                  .name = "mcp__demo__echo",
                                  .arguments = R"({"text":"after refresh"})"}}),
                   ChatTurn("Refreshed."),
               });

    auto call = [&](const std::string& capture) {
      const auto res = RunPikeOnLoop(
          loop, {"-p", "--no-session", "call http mcp"},
          {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
           "PIKE_MOCK_CAPTURE_DIR=" + capture, "PIKE_MCP_CONFIG=" + cfg,
           "PIKE_MCP_CREDENTIALS=" + creds},
          fx.workspace.Path());
      CHECK(res.exit_code == 0);
      CHECK(res.stdout_text == "Refreshed.\n");
      CHECK(res.stderr_text.empty());
      const auto req = ReadJsonFile(capture + "/request-1.json");
      REQUIRE(req.has_value());
      const auto* msgs = req->GetArray("messages");
      REQUIRE(msgs != nullptr);
      REQUIRE(!msgs->empty());
      CHECK(msgs->back().GetString("content") ==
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
    CreateDirectories(cap);
    const RunResult r =
        RunPike(std::move(args),
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + cap, "PIKE_CONFIG_DIR=" + agent,
                 "HOME=" + root.Path() + "/home"},
                ws);
    CHECK(r.exit_code == 0);
    auto doc = ReadJsonFile(cap + "/request-0.json");
    REQUIRE(doc.has_value());
    return std::move(*doc);
  };

  SUBCASE("untrusted workspaces retain user resources and Context Files") {
    auto u = run_cap({"-p", "/hello world"}, root.Path() + "/c1");
    const auto u_sys = u.GetString("system");
    REQUIRE(u_sys.has_value());
    CheckContainsAll(*u_sys, {"WS_CTX", "user-s"});
    CHECK(u_sys->find("PROJ_APPEND") == std::string_view::npos);
    CHECK(RequireAt(RequireField(u, "messages"), 0U).GetString("content") ==
          "/hello world");
  }

  SUBCASE("Project Trust enables project resources and templates") {
    auto t = run_cap({"-p", "-a", "/hello world"}, root.Path() + "/c2");
    const auto t_sys = t.GetString("system");
    REQUIRE(t_sys.has_value());
    CheckContainsAll(*t_sys, {"PROJ_APPEND", "proj-s"});
    CHECK(RequireAt(RequireField(t, "messages"), 0U).GetString("content") ==
          "TMPL:world:def");
  }

  SUBCASE("explicit flags override discovered resources") {
    const std::string extra = root.Path() + "/extra.md";
    WriteFile(extra, "EXTRA:$1");
    auto o = run_cap({"-p", "-a", "-nc", "-ns", "-np", "--system-prompt",
                      "CUSTOM_SYS", "--append-system-prompt", "APP1",
                      "--prompt-template", extra, "/extra val"},
                     root.Path() + "/c3");
    const auto o_sys = o.GetString("system");
    REQUIRE(o_sys.has_value());
    CheckContainsAll(*o_sys, {"CUSTOM_SYS", "APP1"});
    CHECK(o_sys->find("WS_CTX") == std::string_view::npos);
    CHECK(RequireAt(RequireField(o, "messages"), 0U).GetString("content") ==
          "EXTRA:val");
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
    const auto docs = ParseJsonLines(res.stdout_text);
    REQUIRE(docs.size() >= 7);
    CHECK(docs[0].GetString("type") == "session");
    CHECK(docs[0].GetUint64("version") == 3U);
  }

  SUBCASE(
      "ephemeral runs emit body-free read events without a session header") {
    E2eWorkspace fx;
    WriteFile(fx.workspace.Path() + "/hello.txt", "secret-body\nline2\n");
    WriteFile(fx.workspace.Path() + "/dot.png", Make2x2Png());
    WriteTurns(
        fx.scripts.Path(),
        std::array{
            ToolCallTurn({{.id = "tc_txt",
                           .name = "read",
                           .arguments = R"({"path":"hello.txt","limit":1})"},
                          {.id = "tc_img",
                           .name = "read",
                           .arguments = R"({"path":"dot.png"})"}},
                         "Checking."),
            ChatTurn("Done."),
        });

    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "read both"},
        {"PIKE_PROVIDER=mock",
         R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
         "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CHECK(res.exit_code == 0);
    const auto docs = ParseJsonLines(res.stdout_text);
    REQUIRE_FALSE(docs.empty());
    CHECK(docs[0].GetString("type") != "session");

    bool saw_start = false, saw_tc_start = false, saw_tc_end = false,
         saw_settled = false;
    int verified_details = 0;
    auto check_det = [&](std::string_view cid, const pike::json::Value& det) {
      VerifyReadToolDetails(cid, det, "tc_txt", "secret-body", 2);
      ++verified_details;
    };

    for (const auto& d : docs) {
      const auto t_opt = d.GetString("type");
      REQUIRE(t_opt.has_value());
      const std::string_view t = *t_opt;
      saw_start = saw_start || t == "agent_start";
      saw_settled = saw_settled || t == "agent_settled";
      if (t == "message_update") {
        const auto at =
            RequireField(d, "assistantMessageEvent").GetString("type");
        saw_tc_start = saw_tc_start || at == "toolcall_start";
        saw_tc_end = saw_tc_end || at == "toolcall_end";
      } else if (t == "tool_execution_end") {
        const auto cid = d.GetString("toolCallId");
        REQUIRE(cid.has_value());
        check_det(*cid, RequireField(RequireField(d, "result"), "details"));
      } else if (t == "message_end") {
        const auto& msg = RequireField(d, "message");
        if (msg.GetString("role") == "toolResult") {
          const auto cid = msg.GetString("toolCallId");
          REQUIRE(cid.has_value());
          check_det(*cid, RequireField(msg, "details"));
        }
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
    E2eWorkspace fx;
    WriteTurns(fx.scripts.Path(),
               std::array{
                   CodemodeTurn("tc_cm",
                                "console.log('e2e-log'); const n = await "
                                "Promise.resolve(21); return n * 2;"),
                   ChatTurn("Script complete."),
               });

    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "run codemode"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CAPTURE(res.stderr_text);
    CAPTURE(res.stdout_text);
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());

    const auto docs = ParseJsonLines(res.stdout_text);
    bool saw_codemode_end = false;
    for (const auto& d : docs) {
      if (d.GetString("type") == "tool_execution_end" &&
          d.GetString("toolCallId") == "tc_cm") {
        saw_codemode_end = true;
        CHECK(d.GetBool("isError") == false);
        const auto& result_obj = RequireField(d, "result");
        const auto* content = result_obj.GetArray("content");
        REQUIRE(content != nullptr);
        REQUIRE_FALSE(content->empty());
        const auto text = (*content)[0].GetString("text");
        REQUIRE(text.has_value());
        CheckContainsAll(*text, {"42", "<console_output>", "e2e-log"});
        CHECK(RequireField(result_obj, "details").GetString("script_stop") ==
              "completed");
      }
    }
    CHECK(saw_codemode_end);
  }

  SUBCASE("--exclude-tools codemode removes codemode from declared tools") {
    E2eWorkspace fx;
    const RunResult excl =
        RunPike({"--no-session", "--exclude-tools", "codemode", "-p", "hi"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
                fx.workspace.Path());
    CAPTURE(excl.stderr_text);
    CHECK(excl.exit_code == 0);
    const auto req = ReadJsonFile(fx.captures.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    const auto* tools = req->GetArray("tools");
    REQUIRE(tools != nullptr);
    CHECK_FALSE(std::ranges::any_of(*tools, [](const auto& t) {
      const auto* s = t.AsString();
      return s != nullptr && *s == "codemode";
    }));
  }
}

TEST_CASE(
    "Print mode E2E: --mode json streams body-free Script Execution progress "
    "updates with zero orphan nested tool events") {
  E2eWorkspace fx;
  WriteFile(fx.workspace.Path() + "/secret.txt",
            "SECRET_JSON_STREAM_DISK_BODY");
  WriteTurns(
      fx.scripts.Path(),
      std::array{
          CodemodeTurn(
              "tc_cm_prog",
              "const a = await tools.read({ path: 'secret.txt' });\n"
              "const b = await tools.bash({ command: 'cat secret.txt' });\n"
              "return 'FINAL_SCRIPT_VALUE:' + a.trim() + ':' + "
              "b.output.trim();\n"),
          ChatTurn("All done."),
      });

  const RunResult res =
      RunPike({"--no-session", "--mode", "json", "run nested codemode"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
              fx.workspace.Path());
  CAPTURE(res.stderr_text);
  CAPTURE(res.stdout_text);
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.empty());

  const auto docs = ParseJsonLines(res.stdout_text);
  VerifyCodemodeEventStream(
      docs, "tc_cm_prog",
      {"SECRET_JSON_STREAM_DISK_BODY", "FINAL_SCRIPT_VALUE"},
      /*check_budget_lines=*/true);
}

TEST_CASE(
    "Print mode E2E: --mode json emits message_start wire api from "
    "ModelRuntime catalog") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());

  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return JsonResponse(
              R"({"data":[{"id":"claude-local","context_window":200000}]})");
        }
        return StreamBuilder{}
            .AnthropicMessageStart(10)
            .AnthropicText(0, "wire-ok")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 2)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(server.ok());

  cli.WriteConfig(
      R"({"providers":{"local_anth":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() + R"("}}})");

  const auto res = RunPikeOnLoop(
      loop, {"--mode", "json", "--no-session", "--no-mcp", "hello"}, cli.Env(),
      cli.Root());
  INFO("stderr=" << res.stderr_text);
  REQUIRE(res.exit_code == 0);
  const auto events = ParseJsonLines(res.stdout_text);
  const auto it = std::ranges::find_if(events, [](const auto& ev) {
    if (ev.GetString("type") != "message_start") return false;
    const auto* msg = ev.Find("message");
    return msg != nullptr && msg->GetString("role") == "assistant";
  });
  REQUIRE(it != events.end());
  const auto& msg = RequireField(*it, "message");
  CHECK(msg.GetString("api") == "anthropic-messages");
  CHECK(msg.GetString("provider") == "local_anth");
}
