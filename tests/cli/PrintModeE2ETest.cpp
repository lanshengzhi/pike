#include "PikeE2ERunner.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/cli/PrintMode.hpp"
#include "pike/support/ImageUtils.hpp"

#include <csignal>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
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

std::string JsonEscape(std::string_view value) {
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
        JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    sse +=
        "data: {\"id\":\"c0\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"tool_calls\":[{\"index\":" +
        std::to_string(i) + ",\"id\":\"" + calls[i].id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + calls[i].name +
        "\",\"arguments\":\"" + JsonEscape(calls[i].arguments) +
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

class FakeHttpServerProcess {
 public:
  explicit FakeHttpServerProcess(const std::string& mode) {
    int p[2];
    if (::pipe(p) != 0) {
      return;
    }
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(p[1], STDOUT_FILENO);
      ::close(p[0]);
      ::close(p[1]);
      ::execl(PIKE_FAKE_MCP_HTTP_SERVER_BIN, PIKE_FAKE_MCP_HTTP_SERVER_BIN,
              mode.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    ::close(p[1]);
    std::string line;
    for (char c = '\0'; ::read(p[0], &c, 1) == 1 && c != '\n';) {
      line.push_back(c);
    }
    ::close(p[0]);
    if (line.starts_with("url=")) {
      url_ = line.substr(4);
    }
  }
  ~FakeHttpServerProcess() {
    if (pid_ > 0) {
      ::kill(pid_, SIGKILL);
      int st = 0;
      (void)::waitpid(pid_, &st, 0);
    }
  }
  FakeHttpServerProcess(const FakeHttpServerProcess&) = delete;
  FakeHttpServerProcess& operator=(const FakeHttpServerProcess&) = delete;
  [[nodiscard]] const std::string& Url() const { return url_; }

 private:
  pid_t pid_{-1};
  std::string url_{};
};

}  // namespace

TEST_CASE(
    "Print mode E2E: exit codes, stream selection, input validation, and flag "
    "precedence") {
  const std::string hello = "Hello, world \xf0\x9f\x8e\x89\n";
  const std::vector<std::string> mock_hello{
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()};
  const std::vector<std::string> mock_only{"PIKE_PROVIDER=mock"};

  struct CliCase {
    const char* name;
    std::vector<std::string> args;
    std::vector<std::string> env;
    std::string stdin_text;
    int exit_code;
    std::string_view out_substr;
    std::string_view err_substr;
    bool require_empty_out{false};
  };
  const std::vector<CliCase> cases{
      {"mock -p reply", {"-p", "say hello"}, mock_hello, "", 0, hello, ""},
      {"implicit non-TTY prompt", {"say hello"}, mock_hello, "", 0, hello, ""},
      {"canned greeting",
       {"-p", "hi"},
       mock_only,
       "",
       0,
       "Hello from the pike mock adapter.\n",
       ""},
      {"implicit no-prompt help", {}, mock_only, "", 0, "Usage:", ""},
      {"-p no prompt -> usage 2",
       {"-p"},
       mock_only,
       "",
       2,
       "",
       "Error: no prompt provided",
       true},
      {"whitespace prompt -> usage 2",
       {"-p", " \n\t "},
       mock_only,
       "",
       2,
       "",
       "Error: no prompt provided",
       true},
      {"whitespace stdin -> usage 2",
       {"-p", ""},
       mock_only,
       " \n\t ",
       2,
       "",
       "Error: no prompt provided",
       true},
      {"bogus provider",
       {"-p", "hi"},
       {"PIKE_PROVIDER=bogus"},
       "",
       2,
       "",
       "PIKE_PROVIDER",
       true},
      {"invalid recovery retries",
       {"-p", "hi"},
       {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"},
       "",
       2,
       "",
       "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer",
       true},
      {"scripted error",
       {"-p", "fail"},
       {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock limit",
        "PIKE_RECOVERY_MAX_RETRIES=0"},
       "",
       1,
       "",
       "Error[RateLimited]",
       true},
      {"partial text error keeps stdout clean",
       {"-p", "fail"},
       {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
        "PIKE_MOCK_ERROR=UpstreamServerError:mock 500"},
       "",
       1,
       "",
       "partial_output=true",
       true},
      {"aborted run uses ADR-0003 detail",
       {"-p", "abort"},
       {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:mock aborted",
        "PIKE_RECOVERY_MAX_RETRIES=0"},
       "",
       1,
       "",
       "mock aborted\n",
       true},
      {"missing @file -> usage 2",
       {"-p", "@/nonexistent/pike-e2e-file", "go"},
       mock_only,
       "",
       2,
       "",
       "pike-e2e-file",
       true},
      {"--fork/--session beats unreadable @file",
       {"-p", "--fork", "a", "--session", "b", "@/nonexistent/p", "go"},
       mock_only,
       "",
       2,
       "",
       "--fork cannot be combined with --session",
       true},
      {"--resume in -p beats @file",
       {"-p", "--resume", "@/nonexistent/p", "go"},
       mock_only,
       "",
       2,
       "",
       "--resume requires an interactive terminal",
       true},
      {"missing input beats opening missing session",
       {"-p", "--session", "s-missing"},
       mock_only,
       "",
       2,
       "",
       "Error: no prompt provided",
       true},
      {"unreadable @file beats opening session",
       {"-p", "--session", "s-missing", "@/nonexistent/p", "go"},
       mock_only,
       "",
       2,
       "",
       "cannot read @file",
       true},
      {"implicit non-TTY --session without prompt",
       {"--session", "s-missing", " \t "},
       mock_only,
       "",
       2,
       "",
       "requires '-p' or a prompt",
       true},
      {"implicit auto-print --session opens session",
       {"--session", "s-missing", "hello"},
       mock_only,
       "",
       2,
       "",
       "Error[NotFound]",
       true},
  };

  for (const auto& tc : cases) {
    INFO("case=" << tc.name);
    const RunResult res = RunPike(tc.args, tc.env, {}, tc.stdin_text);
    CHECK(res.exit_code == tc.exit_code);
    if (tc.require_empty_out) {
      CHECK(res.stdout_text.empty());
    } else if (!tc.out_substr.empty()) {
      CHECK(res.stdout_text.find(tc.out_substr) != std::string::npos);
    }
    if (tc.err_substr.empty()) {
      CHECK(res.stderr_text.empty());
    } else {
      CHECK(res.stderr_text.find(tc.err_substr) != std::string::npos);
    }
  }

  // Mixed TTY streams do not hang.
  {
    RunStreamOptions opt;
    opt.stdin_tty = true;
    CHECK(RunPikeWithStreams({"say hello"}, mock_hello, opt).stdout_text ==
          hello);
    CHECK(RunPikeWithStreams({}, mock_hello, opt).stdout_text.find("Usage:") !=
          std::string::npos);
    CHECK(RunPikeWithStreams({"-p"}, mock_hello, opt).exit_code == 2);
  }
  {
    TempDir cap;
    std::vector<std::string> env = mock_hello;
    env.push_back("PIKE_MOCK_CAPTURE_DIR=" + cap.Path());
    RunStreamOptions opt;
    opt.stdout_tty = true;
    opt.stdin_text = "piped line\n";
    const auto r = RunPikeWithStreams({"summarize"}, env, opt);
    CHECK(r.exit_code == 0);
    CHECK(r.stdout_text == hello);
    const auto req = ReadJsonFile(cap.Path() + "/request-0.json");
    REQUIRE(req.has_value());
    CHECK((*req)["messages"].get_array()[0]["content"].get_string() ==
          "piped line\nsummarize");
    CHECK(RunPikeWithStreams({}, mock_hello, {.stdout_tty = true})
              .stdout_text.find("Usage:") != std::string::npos);
  }
}

TEST_CASE(
    "Print input: BuildPrintPrompts, multi-prompt @files, stdin, and length "
    "truncation") {
  pike::test::E2eWorkspace fx;
  const std::string f1 = fx.workspace.Path() + "/one.txt";
  const std::string f2 = fx.workspace.Path() + "/two.txt";
  WriteFile(f1, "one body\n");
  WriteFile(f2, "two body\n");

  const std::vector<std::string> p_args{"@" + f1, "first", "@" + f2, "second"};
  const auto prompts = pike::cli::BuildPrintPrompts(p_args, "stdin ctx\n");
  REQUIRE(prompts.has_value());
  REQUIRE(prompts->size() == 2);
  CHECK((*prompts)[0].starts_with("stdin ctx"));
  CHECK((*prompts)[0].find("one body") != std::string::npos);
  CHECK((*prompts)[0].find("two body") != std::string::npos);
  CHECK((*prompts)[1] == "second");
  CHECK(pike::cli::BuildPrintPrompts({}, " \n\t")->empty());
  const std::vector<std::string> missing_args{"@/nonexistent/x"};
  CHECK_FALSE(pike::cli::BuildPrintPrompts(missing_args, "").has_value());

  // Multi-prompt + @files + piped stdin: only final answer printed.
  WriteFile(fx.scripts.Path() + "/turn-0.sse",
            MakeTurnSse("first ans", {}, "stop"));
  WriteFile(fx.scripts.Path() + "/turn-1.sse",
            MakeTurnSse("second ans", {}, "stop"));
  const RunResult multi = RunPike(
      {"-p", "@one.txt", "@two.txt", "first prompt", "--", "second prompt"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
      fx.workspace.Path(), "piped ctx\n");
  CHECK(multi.exit_code == 0);
  CHECK(multi.stdout_text == "second ans\n");
  const auto r0 = ReadJsonFile(fx.captures.Path() + "/request-0.json");
  const auto r1 = ReadJsonFile(fx.captures.Path() + "/request-1.json");
  REQUIRE(r0.has_value());
  REQUIRE(r1.has_value());
  CHECK((*r0)["messages"].get_array()[0]["content"].get_string() ==
        "piped ctx\n<file name=\"one.txt\">\none body\n</file>\n"
        "<file name=\"two.txt\">\ntwo body\n</file>\nfirst prompt");
  CHECK((*r1)["messages"].get_array().size() == 3);

  // Length-truncated answer prints text and exits 1 with warning.
  TempDir len_sse;
  WriteFile(len_sse.Path() + "/turn-0.sse",
            MakeTurnSse("partial ans", {}, "length"));
  const RunResult trunc =
      RunPike({"-p", "truncate"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + len_sse.Path()},
              fx.workspace.Path());
  CHECK(trunc.exit_code == 1);
  CHECK(trunc.stdout_text == "partial ans\n");
  CHECK(trunc.stderr_text.find("finish reason: length") != std::string::npos);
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
      RunPike({"-p", "--no-mcp", "--tools", "+grep,-write", "fix note.txt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path()},
              fx.workspace.Path());
  CHECK(res.exit_code == 0);
  CHECK(res.stdout_text == "Note fixed.\n");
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
  CHECK(tools == std::vector<std::string>{"read", "bash", "edit", "grep"});
  const auto& msgs3 = (*r3)["messages"].get_array();
  REQUIRE(msgs3.size() == 7);
  CHECK(msgs3[2]["content"].get_string().find("1\xE2\x86\x92"
                                              "hello pike\n") !=
        std::string::npos);
  CHECK(msgs3[4]["content"].get_string().find("-hello pike\n+hello world\n") !=
        std::string::npos);
  CHECK(msgs3[6]["content"].get_string().find("pike|true") !=
        std::string::npos);
}

TEST_CASE(
    "Print mode E2E: MCP stdio, bad config, Streamable-HTTP, and OAuth "
    "refresh") {
  SUBCASE("stdio server executes tool and bad config fails before run") {
    pike::test::E2eWorkspace fx;
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(cfg,
              std::string{R"({"mcp_servers":{"demo":{"command":")"} +
                  JsonEscape(PIKE_FAKE_MCP_SERVER_BIN) +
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
    FakeHttpServerProcess server("refresh");
    REQUIRE_FALSE(server.Url().empty());
    const std::string base =
        server.Url().ends_with("/mcp")
            ? server.Url().substr(0, server.Url().size() - 4)
            : server.Url();
    const std::string creds = fx.sessions.Path() + "/credentials.json";
    WriteFile(
        creds,
        std::string{R"({"credentials":[{"server_url":")"} +
            JsonEscape(server.Url()) +
            R"(","access_token":"expired-token","refresh_token":"e2e-refresh-token",)" +
            R"("token_type":"Bearer","expires_at_unix_ms":1000,"client_id":"e2e-client"}]})");
    const std::string cfg = fx.sessions.Path() + "/mcp.json";
    WriteFile(
        cfg,
        std::string{R"({"mcp_servers":{"demo":{"type":"http","url":")"} +
            JsonEscape(server.Url()) +
            R"(","exposure":"direct","timeout":5,"oauth":{"client_id":"e2e-client",)" +
            R"("authorization_endpoint":")" + JsonEscape(base) +
            R"(/authorize","token_endpoint":")" + JsonEscape(base) +
            R"(/token","scope":"tools.read"}}}})");
    WriteFile(fx.scripts.Path() + "/turn-0.sse",
              MakeTurnSse("",
                          {{.id = "c_ref",
                            .name = "mcp__demo__echo",
                            .arguments = R"({"text":"after refresh"})"}},
                          "tool_calls"));
    WriteFile(fx.scripts.Path() + "/turn-1.sse",
              MakeTurnSse("Refreshed.", {}, "stop"));

    const RunResult res =
        RunPike({"-p", "call http mcp"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + fx.captures.Path(),
                 "PIKE_MCP_CONFIG=" + cfg, "PIKE_MCP_CREDENTIALS=" + creds},
                fx.workspace.Path());
    CHECK(res.exit_code == 0);
    CHECK(res.stdout_text == "Refreshed.\n");
    const auto r1 = ReadJsonFile(fx.captures.Path() + "/request-1.json");
    REQUIRE(r1.has_value());
    CHECK((*r1)["messages"].get_array()[2]["content"].get_string() ==
          R"(echo:{"text":"after refresh"})");
    const std::string stored = ReadFile(creds);
    CHECK(stored.find("e2e-fresh-token") != std::string::npos);
    CHECK(stored.find("expired-token") == std::string::npos);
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

  // 1. Untrusted: AGENTS.md + user skill load; project resources gated off.
  auto u = run_cap({"-p", "/hello world"}, root.Path() + "/c1");
  CHECK(u["system"].get_string().find("WS_CTX") != std::string::npos);
  CHECK(u["system"].get_string().find("user-s") != std::string::npos);
  CHECK(u["system"].get_string().find("PROJ_APPEND") == std::string::npos);
  CHECK(u["messages"].get_array()[0]["content"].get_string() == "/hello world");

  // 2. Trusted via -a: unlocks project append, skill, and template expansion.
  auto t = run_cap({"-p", "-a", "/hello world"}, root.Path() + "/c2");
  CHECK(t["system"].get_string().find("PROJ_APPEND") != std::string::npos);
  CHECK(t["system"].get_string().find("proj-s") != std::string::npos);
  CHECK(t["messages"].get_array()[0]["content"].get_string() ==
        "TMPL:world:def");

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

TEST_CASE(
    "Print mode E2E: --mode json emits session header, agent events, and "
    "body-free read details") {
  auto parse_lines = [](const std::string& text) {
    std::vector<glz::generic_u64> docs;
    for (std::size_t pos = 0; pos < text.size();) {
      const std::size_t nl = text.find('\n', pos);
      const std::string line = nl == std::string::npos
                                   ? text.substr(pos)
                                   : text.substr(pos, nl - pos);
      pos = nl == std::string::npos ? text.size() : nl + 1;
      if (!line.empty()) {
        glz::generic_u64 d{};
        REQUIRE(!glz::read_json(d, line));
        docs.push_back(std::move(d));
      }
    }
    return docs;
  };

  // Persisted session emits v3 session header as line 1.
  {
    const RunResult res =
        RunPike({"--mode", "json", "say hello"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(res.exit_code == 0);
    const auto docs = parse_lines(res.stdout_text);
    REQUIRE(docs.size() >= 7);
    CHECK(docs[0]["type"].get_string() == "session");
    CHECK(docs[0]["version"].as<std::uint64_t>() == 3U);
  }

  // --no-session omits header and emits toolcall + execution + body-free read
  // details.
  {
    pike::test::E2eWorkspace fx;
    WriteFile(fx.workspace.Path() + "/hello.txt", "secret-body\nline2\n");
    const std::string png{
        "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR\x00\x00\x00\x02\x00\x00\x00\x02"
        "\x08\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01IDAT\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
        58};
    WriteFile(fx.workspace.Path() + "/dot.png", png);
    const std::string png_b64 =
        pike::Base64Encode(std::span<const std::uint8_t>{
            reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});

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
    const auto docs = parse_lines(res.stdout_text);
    REQUIRE_FALSE(docs.empty());
    CHECK(docs[0]["type"].get_string() != "session");

    bool saw_start = false, saw_tc_start = false, saw_tc_end = false,
         saw_settled = false;
    int verified_details = 0;
    auto check_det = [&](const std::string& cid, const glz::generic_u64& det) {
      std::string raw;
      REQUIRE(!glz::write_json(det, raw));
      CHECK(raw.find("secret-body") == std::string::npos);
      CHECK(raw.find(png_b64) == std::string::npos);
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

  // Terminal error reports diagnostic detail on stderr.
  {
    const RunResult err = RunPike(
        {"--no-session", "--mode", "json", "fail"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:json failure",
         "PIKE_RECOVERY_MAX_RETRIES=0"});
    CHECK(err.exit_code == 1);
    CHECK(err.stderr_text.find("json failure") != std::string::npos);
  }
}
