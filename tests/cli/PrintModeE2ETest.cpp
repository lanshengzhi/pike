#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"

#include <array>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

constexpr std::string_view kHelloOut = "Hello, world \xf0\x9f\x8e\x89\n";

}  // namespace

TEST_CASE("Print mode E2E: prompts, streams, errors, @files, and truncation") {
  const std::vector<std::string> hello_env{
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()};

  SUBCASE("explicit/implicit prompts, built-in mock, and stream/TTY modes") {
    for (const auto& args : {std::vector<std::string>{"-p", "say hello"},
                             std::vector<std::string>{"say hello"}}) {
      CAPTURE(args);
      const auto r = RunPike(args, hello_env);
      CHECK(r.exit_code == 0);
      CHECK(r.stdout_text == kHelloOut);
      CHECK(r.stderr_text.empty());
    }

    const auto built_in = RunPike({"--mode", "json", "--no-session", "hi"},
                                  {"PIKE_PROVIDER=mock"});
    CHECK(built_in.exit_code == 0);
    CHECK(built_in.stderr_text.empty());
    CHECK(std::ranges::any_of(
        ParseJsonLines(built_in.stdout_text), [](const auto& ev) {
          if (ev.GetString("type") != "event" ||
              ev.GetString("event") != "patch") {
            return false;
          }
          const auto* p = ev.Find("patch");
          const auto t = p ? p->GetString("text") : std::nullopt;
          return p && p->GetString("kind") == "assistant_text_delta" && t &&
                 !t->empty();
        }));

    auto check_usage = [](const RunResult& r) {
      CHECK(r.exit_code == 0);
      CheckHas(r.stdout_text, "Usage:");
      CHECK(r.stderr_text.empty());
    };
    check_usage(RunPike({}, hello_env));
    const RunStreamOptions tty_in{.stdin_tty = true};
    const auto p_tty = RunPikeWithStreams({"say hello"}, hello_env, tty_in);
    CHECK(p_tty.exit_code == 0);
    CHECK(p_tty.stdout_text == kHelloOut);
    CHECK(p_tty.stderr_text.empty());
    check_usage(RunPikeWithStreams({}, hello_env, tty_in));
    CHECK(RunPikeWithStreams({"-p"}, hello_env, tty_in).exit_code == 2);

    TempDir cap;
    auto env = hello_env;
    env.push_back("PIKE_MOCK_CAPTURE_DIR=" + cap.Path());
    const auto piped = RunPikeWithStreams(
        {"summarize"}, env, {.stdin_text = "piped line\n", .stdout_tty = true});
    CHECK(piped.exit_code == 0);
    CHECK(piped.stdout_text == kHelloOut);
    CHECK(piped.stderr_text.empty());
    const auto req = ReadJsonFile(cap.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    CHECK(RequireArray(*req, "messages")[0].GetString("content") ==
          "piped line\nsummarize");
    check_usage(RunPikeWithStreams({}, hello_env, {.stdout_tty = true}));
  }

  SUBCASE("invalid prompts/options (exit 2) and failed/aborted runs (exit 1)") {
    const std::vector<std::string> mock{"PIKE_PROVIDER=mock"};
    const std::string miss = "/nonexistent/pike-e2e-file";
    struct BadRow {
      const char* name;
      std::vector<std::string> args, env;
      std::string in{};
      std::vector<std::string_view> has{}, lacks{};
    };
    for (const auto& tc : std::array<BadRow, 12>{
             {{"bare -p", {"-p"}, mock},
              {"whitespace arg", {"-p", " \n\t "}, mock},
              {"whitespace stdin", {"-p", ""}, mock, " \n\t "},
              {"-p missing session",
               {"-p", "--session", "s-missing"},
               mock,
               {},
               {},
               {"Error[NotFound]"}},
              {"unknown provider", {"-p", "hi"}, {"PIKE_PROVIDER=bogus"}},
              {"negative retries",
               {"-p", "hi"},
               {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"}},
              {"--fork+--session before @file",
               {"-p", "--fork", "a", "--session", "b", "@" + miss, "go"},
               mock,
               {},
               {"--fork"},
               {miss}},
              {"--resume in -p before @file",
               {"-p", "--resume", "@" + miss, "go"},
               mock,
               {},
               {"--resume"},
               {miss}},
              {"missing @file", {"-p", "@" + miss, "go"}, mock, {}, {miss}},
              {"missing @file before session",
               {"-p", "--session", "s-missing", "@" + miss, "go"},
               mock,
               {},
               {miss},
               {"Error[NotFound]"}},
              {"blank prompt with --session",
               {"--session", "s-missing", " \t "},
               mock,
               {},
               {},
               {"Error[NotFound]"}},
              {"missing --session with prompt",
               {"--session", "s-missing", "hello"},
               mock,
               {},
               {"Error[NotFound]"}}}}) {
      CAPTURE(tc.name);
      const auto r = RunPike(tc.args, tc.env, {}, tc.in);
      CHECK(r.exit_code == 2);
      CHECK(r.stdout_text.empty());
      CHECK_FALSE(r.stderr_text.empty());
      for (std::string_view s : tc.has) CheckHas(r.stderr_text, s);
      for (std::string_view s : tc.lacks) CheckLacks(r.stderr_text, s);
    }

    struct FailRow {
      const char *name, *prompt;
      std::vector<std::string> env;
      std::string_view needle;
    };
    for (const auto& tc : std::array<FailRow, 3>{
             {{"typed error",
               "fail",
               {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock limit",
                "PIKE_RECOVERY_MAX_RETRIES=0"},
               "Error[RateLimited]"},
              {"partial+error",
               "fail",
               {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                "PIKE_MOCK_ERROR=UpstreamServerError:mock 500"},
               "partial_output=true"},
              {"aborted",
               "abort",
               {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:mock aborted",
                "PIKE_RECOVERY_MAX_RETRIES=0"},
               "mock aborted"}}}) {
      CAPTURE(tc.name);
      const auto r = RunPike({"-p", tc.prompt}, tc.env);
      CHECK(r.exit_code == 1);
      CHECK(r.stdout_text.empty());
      CHECK_FALSE(r.stderr_text.empty());
      CheckHas(r.stderr_text, tc.needle);
    }
  }

  SUBCASE("@files + stdin multi-prompt and length truncation") {
    E2eWorkspace fx;
    WriteFile(fx.workspace.Path() + "/one.txt", "one body\n");
    WriteFile(fx.workspace.Path() + "/two.txt", "two body\n");
    WriteTurns(fx.scripts.Path(),
               std::array{ChatTurn("first ans"), ChatTurn("second ans")});
    const auto multi = RunPikeWithStreams(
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
    const auto& m0 = RequireArray(*r0, "messages");
    const auto& m1 = RequireArray(*r1, "messages", 3U);
    CHECK(m0[0].GetString("content") ==
          "piped ctx\n<file name=\"one.txt\">\none body\n</file>\n"
          "<file name=\"two.txt\">\ntwo body\n</file>\nfirst prompt");
    CHECK(m1[0].GetString("content") == m0[0].GetString("content"));
    CHECK(m1[1].GetString("role") == "assistant");
    CHECK(m1[1].GetString("content") == "first ans");
    CHECK(m1[2].GetString("role") == "user");
    CHECK(m1[2].GetString("content") == "second prompt");

    TempDir len_sse;
    WriteFile(len_sse.Path() + "/turn-0.sse",
              ChatTurn("partial ans", {}, "length"));
    const auto tr =
        RunPike({"-p", "truncate"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + len_sse.Path()},
                fx.workspace.Path());
    CHECK(tr.exit_code == 1);
    CHECK(tr.stdout_text == "partial ans\n");
    CHECK_FALSE(tr.stderr_text.empty());
  }
}

TEST_CASE("Print mode E2E: tools loop, MCP stdio/HTTP+OAuth, and resources") {
  SUBCASE("multi-turn read/edit/bash loop and --tools / AI_AGENT env") {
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
            ChatTurn("Note fixed.")});
    const auto res =
        RunPike({"--mode", "json", "--no-session", "--no-mcp", "--tools",
                 "+grep,-write", "fix note.txt"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
                fx.workspace.Path());
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());
    CHECK(ReadFile(fx.workspace.Path() + "/note.txt") == "hello world\n");
    const auto evs = ParseJsonLines(res.stdout_text);
    std::vector<std::string> done;
    for (const auto& ev : evs) {
      if (ev.GetString("type") == "event" && ev.GetString("event") == "patch") {
        const auto* p = ev.Find("patch");
        if (p && p->GetString("kind") == "tool_completed") {
          const auto* rec = p->Find("record");
          REQUIRE(rec != nullptr);
          CHECK(rec->GetBool("success") == true);
          done.emplace_back(p->GetString("tool_call_id").value_or(""));
        }
      }
    }
    CHECK(done == std::vector<std::string>{"c_rd", "c_ed", "c_sh"});
    const auto r0 = ReadJsonFile(fx.captures.Path() + "/request-0.json");
    const auto r3 = ReadJsonFile(fx.captures.Path() + "/request-3.json");
    REQUIRE(r0.has_value());
    REQUIRE(r3.has_value());
    std::vector<std::string> tools;
    for (const auto& t : RequireArray(*r0, "tools"))
      tools.push_back(*t.AsString());
    for (std::string_view exp : {"grep", "read", "edit", "bash"}) {
      CAPTURE(exp);
      CHECK(ContainsName(tools, exp));
    }
    CHECK_FALSE(ContainsName(tools, "write"));
    const auto& m3 = RequireArray(*r3, "messages", 7U);
    CheckHas(m3[2].GetString("content").value_or(""), "hello pike");
    CHECK(m3[6].GetString("content") == "pike|true");
    CHECK(std::ranges::any_of(evs, [](const auto& ev) {
      const auto* p = ev.Find("patch");
      return ev.GetString("type") == "event" &&
             ev.GetString("event") == "patch" && p &&
             p->GetString("kind") == "assistant_text_delta" &&
             p->GetString("text") == "Note fixed.";
    }));
  }

  SUBCASE("MCP stdio, bad config, and Streamable-HTTP OAuth token refresh") {
    E2eWorkspace fx;
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(cfg, MakeFakeProjectMcpJson("demo", "normal", "direct"));
    WriteTurns(
        fx.scripts.Path(),
        std::array{ToolCallTurn({{.id = "c_mcp",
                                  .name = "mcp__demo__echo",
                                  .arguments = R"({"text":"hello mcp"})"}}),
                   ChatTurn("MCP replied.")});
    const auto ok =
        RunPike({"-p", "use mcp"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path(),
                 "PIKE_MCP_CONFIG=" + cfg},
                fx.workspace.Path());
    CHECK(ok.exit_code == 0);
    CHECK(ok.stdout_text == "MCP replied.\n");
    const auto r1 = ReadJsonFile(fx.captures.Path() + "/request-1.json");
    REQUIRE(r1.has_value());
    CHECK(JsonPath(*r1, "messages", 2U).GetString("content") ==
          R"({"name":"echo","arguments":{"text":"hello mcp"}})");

    const std::string bad_cfg = fx.sessions.Path() + "/bad.json";
    WriteFile(
        bad_cfg,
        R"({"mcp_servers":{"broken":{"command":"/nonexistent/pike-mcp"}}})");
    const auto bad = RunPike(
        {"-p", "hi"}, {"PIKE_PROVIDER=mock", "PIKE_MCP_CONFIG=" + bad_cfg},
        fx.workspace.Path());
    CHECK(bad.exit_code == 2);
    CheckHas(bad.stderr_text, "broken");

    EventLoop loop;
    testing::FakeMcpHttpServer srv{
        loop, {.bearer_token = "fixture-new-access", .require_bearer = true}};
    testing::FakeOAuthTokenServer oauth{loop,
                                        {.access_token = "fixture-new-access"}};
    REQUIRE(srv.ok());
    REQUIRE(oauth.ok());
    oauth.SetExpectedRefreshToken("fixture-old-refresh");
    const std::string creds = fx.sessions.Path() + "/credentials.json";
    REQUIRE(testing::WriteSeededCredentialStore(
        creds, srv.McpUrl(), "fixture-expired-access", "fixture-old-refresh",
        1000, "e2e-client"));
    WriteFile(
        cfg,
        std::string{R"({"mcp_servers":{"demo":{"type":"http","url":")"} +
            srv.McpUrl() +
            R"(","exposure":"direct","timeout":5,"oauth":{"client_id":"e2e-client","authorization_endpoint":")" +
            oauth.AuthorizationEndpoint() + R"(","token_endpoint":")" +
            oauth.TokenEndpoint() + R"(","scope":"tools.read"}}}})");
    WriteTurns(
        fx.scripts.Path(),
        std::array{ToolCallTurn({{.id = "c_ref",
                                  .name = "mcp__demo__echo",
                                  .arguments = R"({"text":"after refresh"})"}}),
                   ChatTurn("Refreshed.")});
    auto call = [&](const std::string& cap) {
      const auto r = RunPikeOnLoop(
          loop, {"-p", "--no-session", "call http mcp"},
          {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
           "PIKE_MOCK_CAPTURE_DIR=" + cap, "PIKE_MCP_CONFIG=" + cfg,
           "PIKE_MCP_CREDENTIALS=" + creds},
          fx.workspace.Path());
      CHECK(r.exit_code == 0);
      CHECK(r.stdout_text == "Refreshed.\n");
      CHECK(r.stderr_text.empty());
      const auto req = ReadJsonFile(cap + "/request-1.json");
      REQUIRE(req.has_value());
      CHECK(RequireArray(*req, "messages").back().GetString("content") ==
            R"(echo:{"text":"after refresh"})");
    };
    call(fx.captures.Path());
    REQUIRE(oauth.requests().size() == 1);
    CHECK(srv.CountRpcMethod("tools/call") == 1);
    oauth.FailWith(400, "invalid_grant");
    TempDir cap2;
    call(cap2.Path());
    CHECK(oauth.requests().size() == 1);
    CHECK(srv.CountRpcMethod("tools/call") == 2);
  }

  SUBCASE(
      "Project Trust, Context Files, Skills, Templates, and CLI overrides") {
    TempDir root;
    const std::string agent = root.Path() + "/agent", ws = root.Path() + "/ws",
                      extra = root.Path() + "/extra.md";
    REQUIRE(TryWriteFileWithParents(ws + "/AGENTS.md", "WS_CTX"));
    REQUIRE(
        TryWriteFileWithParents(ws + "/.pike/APPEND_SYSTEM.md", "PROJ_APPEND"));
    REQUIRE(TryWriteFileWithParents(ws + "/.pike/skills/proj-s/SKILL.md",
                                    "---\ndescription: P\n---\nBody."));
    REQUIRE(TryWriteFileWithParents(ws + "/.pike/prompts/hello.md",
                                    "TMPL:$1:${2:-def}"));
    REQUIRE(TryWriteFileWithParents(agent + "/skills/user-s/SKILL.md",
                                    "---\ndescription: U\n---\nUBody."));
    WriteFile(extra, "EXTRA:$1");

    struct ResCase {
      const char* name;
      std::vector<std::string> args;
      std::vector<std::string_view> has, lacks;
      std::string_view msg0;
    };
    int idx = 0;
    for (const auto& tc : std::array<ResCase, 3>{
             {{"untrusted",
               {"-p", "/hello world"},
               {"WS_CTX", "user-s"},
               {"PROJ_APPEND"},
               "/hello world"},
              {"trusted",
               {"-p", "-a", "/hello world"},
               {"PROJ_APPEND", "proj-s"},
               {},
               "TMPL:world:def"},
              {"overrides",
               {"-p", "-a", "-nc", "-ns", "-np", "--system-prompt",
                "CUSTOM_SYS", "--append-system-prompt", "APP1",
                "--prompt-template", extra, "/extra val"},
               {"CUSTOM_SYS", "APP1"},
               {"WS_CTX"},
               "EXTRA:val"}}}) {
      CAPTURE(tc.name);
      const std::string cap = root.Path() + "/c" + std::to_string(++idx);
      CreateDirectories(cap);
      const auto r =
          RunPike(tc.args,
                  {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                   "PIKE_MOCK_CAPTURE_DIR=" + cap, "PIKE_CONFIG_DIR=" + agent,
                   "HOME=" + root.Path() + "/home"},
                  ws);
      CHECK(r.exit_code == 0);
      const auto doc = ReadJsonFile(cap + "/request-0.json");
      REQUIRE(doc.has_value());
      const auto sys = doc->GetString("system");
      REQUIRE(sys.has_value());
      for (std::string_view s : tc.has) CheckHas(*sys, s);
      for (std::string_view s : tc.lacks) CheckLacks(*sys, s);
      CHECK(JsonPath(*doc, "messages", 0U).GetString("content") == tc.msg0);
    }
  }
}

TEST_CASE("Print mode E2E: --mode json events, codemode, and wire api") {
  SUBCASE("persisted snapshot, body-free read details, and errors") {
    const auto r =
        RunPike({"--mode", "json", "say hello"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(r.exit_code == 0);
    const auto docs = ParseJsonLines(r.stdout_text);
    REQUIRE(docs.size() >= 4);
    CHECK(docs[0].GetString("type") == "event");
    CHECK(docs[0].GetString("event") == "snapshot");
    CHECK(RequireField(docs[0], "snapshot").GetBool("persisted") == true);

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
            ChatTurn("Done.")});
    const auto rd = RunPike(
        {"--no-session", "--mode", "json", "read both"},
        {"PIKE_PROVIDER=mock",
         R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
         "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CHECK(rd.exit_code == 0);
    const auto rdocs = ParseJsonLines(rd.stdout_text);
    REQUIRE_FALSE(rdocs.empty());
    CHECK(rdocs[0].GetString("event") == "snapshot");
    CHECK(RequireField(rdocs[0], "snapshot").GetBool("persisted") == false);
    bool saw_admitted = false, saw_tcd = false, saw_finished = false;
    int verified = 0;
    for (const auto& d : rdocs) {
      if (d.GetString("type") != "event" || d.GetString("event") != "patch") {
        continue;
      }
      const auto& p = RequireField(d, "patch");
      const auto k = p.GetString("kind");
      REQUIRE(k.has_value());
      saw_admitted |= (*k == "prompt_admitted");
      saw_tcd |= (*k == "assistant_tool_call_delta");
      saw_finished |= (*k == "run_finished");
      if (*k == "tool_completed") {
        const auto& rec = RequireField(p, "record");
        const auto det_str = rec.GetString("details_json");
        REQUIRE(det_str.has_value());
        VerifyReadToolDetails(*p.GetString("tool_call_id"), ParseJson(*det_str),
                              "tc_txt", "secret-body", 2);
        ++verified;
      }
    }
    CHECK(saw_admitted);
    CHECK(saw_tcd);
    CHECK(saw_finished);
    CHECK(verified == 2);

    const auto err = RunPike(
        {"--no-session", "--mode", "json", "fail"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:json failure",
         "PIKE_RECOVERY_MAX_RETRIES=0"});
    CHECK(err.exit_code == 1);
    CheckHas(err.stderr_text, "json failure");
  }

  SUBCASE("codemode script, --exclude-tools, and live progress updates") {
    E2eWorkspace fx;
    WriteTurns(fx.scripts.Path(),
               std::array{CodemodeTurn("tc_cm",
                                       "console.log('e2e-log');const n=await "
                                       "Promise.resolve(21);return n*2;"),
                          ChatTurn("Script complete.")});
    const auto r = RunPike(
        {"--no-session", "--tools", "+codemode", "--mode", "json",
         "run codemode"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CHECK(r.exit_code == 0);
    CHECK(r.stderr_text.empty());
    bool saw = false;
    for (const auto& d : ParseJsonLines(r.stdout_text)) {
      if (d.GetString("type") != "event" || d.GetString("event") != "patch") {
        continue;
      }
      const auto& p = RequireField(d, "patch");
      if (p.GetString("kind") == "tool_completed" &&
          p.GetString("tool_call_id") == "tc_cm") {
        saw = true;
        const auto& rec = RequireField(p, "record");
        CHECK(rec.GetBool("success") == true);
        CheckContainsAll(*rec.GetString("content"),
                         {"42", "<console_output>", "e2e-log"});
        CHECK(ParseJson(*rec.GetString("details_json"))
                  .GetString("script_stop") == "completed");
      }
    }
    CHECK(saw);

    auto has_tool = [](const pike::json::Value& req, std::string_view name) {
      return std::ranges::any_of(RequireArray(req, "tools"),
                                 [&](const auto& t) {
                                   const auto* s = t.AsString();
                                   return s && *s == name;
                                 });
    };

    const auto def =
        RunPike({"--no-session", "-p", "hi"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
                fx.workspace.Path());
    CHECK(def.exit_code == 0);
    const auto def_req = ReadJsonFile(fx.captures.Path() + "/request-0.json");
    REQUIRE(def_req.has_value());
    CHECK_FALSE(has_tool(*def_req, "codemode"));
    CHECK(has_tool(*def_req, "read"));
    CHECK(has_tool(*def_req, "grep"));
    CHECK(has_tool(*def_req, "find"));

    TempDir opt_in_cap;
    const auto opt_in =
        RunPike({"--no-session", "--tools", "+codemode", "-p", "hi"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + opt_in_cap.Path()},
                fx.workspace.Path());
    CHECK(opt_in.exit_code == 0);
    const auto opt_req = ReadJsonFile(opt_in_cap.Path() + "/request-0.json");
    REQUIRE(opt_req.has_value());
    CHECK(has_tool(*opt_req, "codemode"));

    TempDir excl_cap;
    const auto excl =
        RunPike({"--no-session", "--tools", "+codemode", "--exclude-tools",
                 "codemode", "-p", "hi"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + excl_cap.Path()},
                fx.workspace.Path());
    CHECK(excl.exit_code == 0);
    const auto req = ReadJsonFile(excl_cap.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    CHECK_FALSE(has_tool(*req, "codemode"));

    WriteFile(fx.workspace.Path() + "/secret.txt",
              "SECRET_JSON_STREAM_DISK_BODY");
    WriteTurns(
        fx.scripts.Path(),
        std::array{
            CodemodeTurn(
                "tc_cm_prog",
                "const a=await tools.read({path:'secret.txt'});"
                "const b=await tools.bash({command:'cat secret.txt'});"
                "return 'FINAL_SCRIPT_VALUE:'+a.trim()+':'+b.output.trim();"),
            ChatTurn("All done.")});
    const auto prog = RunPike(
        {"--no-session", "--tools", "+codemode", "--mode", "json",
         "run nested codemode"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path()},
        fx.workspace.Path());
    CHECK(prog.exit_code == 0);
    CHECK(prog.stderr_text.empty());
    bool saw_prog = false, saw_done = false;
    for (const auto& d : ParseJsonLines(prog.stdout_text)) {
      if (d.GetString("type") != "event" || d.GetString("event") != "patch") {
        continue;
      }
      const auto& p = RequireField(d, "patch");
      const auto k = p.GetString("kind");
      if (k == "tool_progress_updated" &&
          p.GetString("tool_call_id") == "tc_cm_prog") {
        saw_prog = true;
        const std::string_view pj = p.GetString("progress_json").value_or("");
        CheckLacks(pj, "SECRET_JSON_STREAM_DISK_BODY");
        CheckLacks(pj, "FINAL_SCRIPT_VALUE");
      } else if (k == "tool_completed" &&
                 p.GetString("tool_call_id") == "tc_cm_prog") {
        saw_done = true;
        const auto& rec = RequireField(p, "record");
        CheckContainsAll(
            *rec.GetString("content"),
            {"FINAL_SCRIPT_VALUE", "SECRET_JSON_STREAM_DISK_BODY"});
        const std::string_view det = rec.GetString("details_json").value_or("");
        CheckLacks(det, "SECRET_JSON_STREAM_DISK_BODY");
      }
    }
    CHECK(saw_prog);
    CHECK(saw_done);
  }

  SUBCASE(
      "assistant record provider/model resolved from ModelRuntime catalog") {
    IsolatedCliEnv cli;
    EventLoop loop;
    testing::LoopbackHttpServer srv{
        loop, [](std::string_view req) -> testing::HttpResponseScript {
          if (req.starts_with("GET "))
            return JsonResponse(
                R"({"data":[{"id":"claude-local","context_window":200000}]})");
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "wire-ok")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 2)
              .AnthropicMessageStop()
              .Response();
        }};
    REQUIRE(srv.ok());
    cli.WriteConfig(
        R"({"providers":{"local_anth":{"protocol":"anthropic_messages","base_url":")" +
        srv.BaseUrl() + R"("}}})");
    const auto r = RunPikeOnLoop(
        loop, {"--mode", "json", "--no-session", "--no-mcp", "hello"},
        cli.Env(), cli.Root());
    REQUIRE(r.exit_code == 0);
    const auto evs = ParseJsonLines(r.stdout_text);
    const auto it = std::ranges::find_if(evs, [](const auto& ev) {
      if (ev.GetString("type") != "event" || ev.GetString("event") != "patch") {
        return false;
      }
      const auto* p = ev.Find("patch");
      const auto* rec = p ? p->Find("record") : nullptr;
      return p && p->GetString("kind") == "record_appended" && rec &&
             rec->GetString("type") == "assistant";
    });
    REQUIRE(it != evs.end());
    const auto& rec = RequireField(RequireField(*it, "patch"), "record");
    CHECK(rec.GetString("provider") == "local_anth");
    CHECK(rec.GetString("model") == "local_anth/claude-local");
  }

  SUBCASE(
      "ask_user returns immediate soft tool error in -p and --mode json "
      "without hanging or aborting") {
    TempDir mock_dir;
    const std::string ask_turn =
        "data: {\"id\":\"m1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
        "\"assistant\",\"tool_calls\":[{\"index\":0,\"id\":\"ask_ni_1\","
        "\"type\":\"function\",\"function\":{\"name\":\"ask_user\","
        "\"arguments\":\"{\\\"questions\\\":[{\\\"id\\\":\\\"q1\\\","
        "\\\"header\\\":\\\"Mode\\\",\\\"question\\\":\\\"Which one?\\\"}]}\""
        "}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"m1\",\"choices\":[{\"index\":0,\"delta\":{},"
        "\"finish_reason\":\"tool_calls\"}],\"usage\":{\"prompt_tokens\":10,"
        "\"completion_tokens\":5,\"total_tokens\":15}}\n\n"
        "data: [DONE]\n\n";
    const std::string final_turn =
        "data: {\"id\":\"m2\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
        "\"assistant\",\"content\":\"Proceeded non-interactively.\"},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"m2\",\"choices\":[{\"index\":0,\"delta\":{},"
        "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":20,"
        "\"completion_tokens\":6,\"total_tokens\":26}}\n\n"
        "data: [DONE]\n\n";
    WriteFile(mock_dir.Path() + "/turn-0.sse", ask_turn);
    WriteFile(mock_dir.Path() + "/turn-1.sse", final_turn);

    const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                       "PIKE_MOCK_SSE_DIR=" + mock_dir.Path()};

    // 1. -p mode completes cleanly with final assistant output.
    const auto p_res = RunPike({"-p", "--no-session", "decide"}, env);
    CAPTURE(p_res.stderr_text);
    CHECK(p_res.exit_code == 0);
    CheckHas(p_res.stdout_text, "Proceeded non-interactively.");

    // 2. --mode json emits failed ask_user tool_completed with non_interactive
    // details and run_finished outcome=completed (never hangs or aborts).
    const auto j_res =
        RunPike({"--mode", "json", "--no-session", "decide"}, env);
    CAPTURE(j_res.stderr_text);
    CHECK(j_res.exit_code == 0);
    bool saw_soft_error = false;
    bool saw_completed = false;
    for (const auto& ev : ParseJsonLines(j_res.stdout_text)) {
      if (ev.GetString("type") != "event" || ev.GetString("event") != "patch") {
        continue;
      }
      const auto* p = ev.Find("patch");
      if (!p) continue;
      if (p->GetString("kind") == "tool_completed" &&
          p->GetString("tool_call_id") == "ask_ni_1") {
        const auto rec = RequireField(*p, "record");
        CHECK(rec.GetBool("success") == false);
        const auto details = rec.GetString("details_json").value_or("");
        CheckHas(details, "non_interactive");
        saw_soft_error = true;
      }
      if (p->GetString("kind") == "run_finished") {
        CHECK(p->GetString("outcome") == "completed");
        saw_completed = true;
      }
    }
    CHECK(saw_soft_error);
    CHECK(saw_completed);
  }
}
