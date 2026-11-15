#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "PikeE2ERunner.hpp"

using pike::test::RunPike;
using pike::test::RunResult;

namespace {

std::string HelloFixturePath() { return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse"; }

std::string AnthropicFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_anthropic_hello.sse";
}

}  // namespace

TEST_CASE("Print mode E2E: PIKE_PROVIDER=mock pike --print streams the reply") {
  const RunResult result =
      RunPike({"--print", "say hello"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE("Print mode E2E: scripted structured error fails non-zero with a diagnostic trace") {
  const RunResult result =
      RunPike({"--print", "trigger failure"},
              {"PIKE_PROVIDER=mock",
               "PIKE_MOCK_ERROR=RateLimited:mock rate limit hit",
               "PIKE_RECOVERY_MAX_RETRIES=0"});

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("Error[RateLimited]") != std::string::npos);
  CHECK(result.stderr_text.find("mock rate limit hit") != std::string::npos);
}

TEST_CASE("Print mode E2E: PIKE_RECOVERY_MAX_RETRIES rejects invalid values") {
  const RunResult result =
      RunPike({"--print", "hi"},
              {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"});
  CHECK(result.exit_code == 2);
  CHECK(result.stderr_text.find("PIKE_RECOVERY_MAX_RETRIES") !=
        std::string::npos);
}

TEST_CASE("Print mode E2E: partial output is streamed before a terminal error") {
  const RunResult result = RunPike(
      {"--print", "partial failure"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
       "PIKE_MOCK_ERROR=UpstreamServerError:mock upstream 500"});

  CHECK(result.exit_code != 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.find("Error[UpstreamServerError]") != std::string::npos);
  CHECK(result.stderr_text.find("partial_output=true") != std::string::npos);
}

TEST_CASE("Print mode E2E: provider selection is explicit") {
  SUBCASE("unsupported provider is rejected") {
    const RunResult result =
        RunPike({"--print", "hi"}, {"PIKE_PROVIDER=bogus"});
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("bogus") != std::string::npos);
    CHECK(result.stderr_text.find("PIKE_PROVIDER") != std::string::npos);
  }

  SUBCASE("missing provider is rejected") {
    const RunResult result = RunPike({"--print", "hi"}, {});
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("PIKE_PROVIDER") != std::string::npos);
  }

  SUBCASE("mock provider accepts print mode without a prompt argument") {
    const RunResult result = RunPike({"--print"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
  }

  SUBCASE("mock provider without a fixture streams the canned greeting") {
    const RunResult result = RunPike({"--print", "hi"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
  }
}

TEST_CASE("Print mode E2E: recorded Anthropic streams replay through the mock adapter") {
  const RunResult result =
      RunPike({"--print", "weather in Paris?"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_FORMAT=anthropic",
               "PIKE_MOCK_SSE=" + AnthropicFixturePath()});

  CHECK(result.exit_code == 0);
  // Only TextDeltas reach stdout: "Hello from " + "Anthropic.".
  CHECK(result.stdout_text == "Hello from Anthropic.\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE("Print mode E2E: anthropic provider validates its configuration") {
  SUBCASE("missing API key is a configuration error") {
    const RunResult result =
        RunPike({"--print", "hi"}, {"PIKE_PROVIDER=anthropic"});
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("PIKE_API_KEY") != std::string::npos);
  }

  SUBCASE("missing model is a configuration error") {
    const RunResult result = RunPike({"--print", "hi"},
                                     {"PIKE_PROVIDER=anthropic",
                                      "PIKE_API_KEY=test-key"});
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("PIKE_MODEL") != std::string::npos);
  }
}

namespace {

// JSON-escapes a string for embedding as a JSON string value.
std::string JsonEscape(std::string_view value) {
  std::string out;
  for (const char c : value) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      default:
        out += c;
    }
  }
  return out;
}

struct ScriptedToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
};

// Builds one recorded-OpenAI-SSE mock turn: optional assistant text, optional
// tool calls, then the terminal finish chunk.
std::string MakeTurnSse(const std::string& text,
                        const std::vector<ScriptedToolCall>& calls,
                        const std::string& finish_reason) {
  std::string sse =
      "data: {\"id\":\"chatcmpl-e2e\",\"object\":\"chat.completion.chunk\","
      "\"created\":1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":0,"
      "\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":null}]}\n\n";
  if (!text.empty()) {
    sse += "data: {\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
           JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const ScriptedToolCall& call = calls[i];
    sse += "data: {\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{" +
           std::string{"\"index\":"} + std::to_string(i) +
           ",\"id\":\"" + call.id +
           "\",\"type\":\"function\",\"function\":{\"name\":\"" + call.name +
           "\",\"arguments\":\"" + JsonEscape(call.arguments) + "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse += "data: [DONE]\n\n";
  sse += "data: {\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"" +
         finish_reason + "\"}]}\n\n";
  return sse;
}

class TempDir {
 public:
  TempDir(const char* tmpl) {
    std::vector<char> buf(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buf.data()) != nullptr) {
      path_ = buf.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteFile(const std::string& path, const std::string& content) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), f) == content.size());
  REQUIRE(std::fclose(f) == 0);
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  REQUIRE(std::fclose(f) == 0);
  return content;
}

std::optional<glz::generic> ReadJsonFile(const std::string& path) {
  const std::string text = ReadFile(path);
  glz::generic doc{};
  if (glz::read_json(doc, text)) {
    return std::nullopt;
  }
  return doc;
}

}  // namespace

TEST_CASE("Print mode E2E: mock multi-turn loop reads, edits, verifies, and feeds results back") {
  TempDir workspace{"/tmp/pike-e2e-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mock-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  REQUIRE(!capture_dir.Path().empty());

  // The workspace starts with a note the agent must fix.
  WriteFile(workspace.Path() + "/note.txt", "hello pike\n");

  // Turn 0: read the file. Turn 1: edit it. Turn 2: verify with bash.
  // Turn 3: final answer with no tool calls.
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("Reading the note. ",
                        {ScriptedToolCall{.id = "call_read",
                                          .name = "read",
                                          .arguments = R"({"path":"note.txt"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Editing. ",
                        {ScriptedToolCall{.id = "call_edit",
                                          .name = "edit",
                                          .arguments =
                                              R"({"path":"note.txt","edits":[{"oldText":"hello pike","newText":"hello world"}]})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-2.sse",
            MakeTurnSse("Verifying. ",
                        {ScriptedToolCall{.id = "call_verify",
                                          .name = "bash",
                                          .arguments = R"({"command":"grep -q 'hello world' note.txt"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-3.sse",
            MakeTurnSse("Note fixed.", {}, "stop"));

  const RunResult result = RunPike(
      {"--print", "please fix note.txt"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()},
      workspace.Path());

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Reading the note. Editing. Verifying. Note fixed.\n");
  CHECK(result.stderr_text.empty());
  // The tool loop actually executed inside the temporary workspace.
  CHECK(ReadFile(workspace.Path() + "/note.txt") == "hello world\n");

  // Every request the model saw is captured at the MockAdapter seam. The
  // second turn must contain the read result (not just the original
  // prompt), and the fourth turn must contain every prior tool result,
  // proving the multi-turn feedback loop rather than four independent runs.
  const auto request0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  const auto request3 = ReadJsonFile(capture_dir.Path() + "/request-3.json");
  REQUIRE(request0.has_value());
  REQUIRE(request1.has_value());
  REQUIRE(request3.has_value());

  CHECK((*request0)["tools"].get_array().size() == 5);
  std::vector<std::string> advertised_tools;
  for (const auto& tool : (*request0)["tools"].get_array()) {
    advertised_tools.push_back(tool.get_string());
  }
  CHECK(advertised_tools ==
        std::vector<std::string>{"read", "write", "edit", "bash", "codemode"});
  const std::string system_prompt = (*request0)["system"].get_string();
  CHECK(system_prompt.find("read, write, edit") != std::string::npos);
  CHECK(system_prompt.find("edits: [{ oldText, newText }]") !=
        std::string::npos);
  const auto& messages1 = (*request1)["messages"].get_array();
  REQUIRE(messages1.size() == 3);
  CHECK(messages1[0]["role"].get_string() == "user");
  CHECK(messages1[1]["role"].get_string() == "assistant");
  REQUIRE(messages1[1]["tool_calls"].get_array().size() == 1);
  CHECK(messages1[1]["tool_calls"].get_array()[0]["id"].get_string() ==
        "call_read");
  CHECK(messages1[2]["role"].get_string() == "tool");
  CHECK(messages1[2]["tool_call_id"].get_string() == "call_read");
  CHECK(messages1[2]["content"].get_string() == "hello pike\n");

  const auto& messages3 = (*request3)["messages"].get_array();
  REQUIRE(messages3.size() == 7);
  CHECK(messages3[2]["tool_call_id"].get_string() == "call_read");
  CHECK(messages3[2]["content"].get_string() == "hello pike\n");
  CHECK(messages3[4]["tool_call_id"].get_string() == "call_edit");
  CHECK(messages3[4]["content"].get_string() == "edited note.txt");
  CHECK(messages3[6]["tool_call_id"].get_string() == "call_verify");
  CHECK(messages3[6]["content"].get_string().find("exit_code=0") !=
        std::string::npos);
}

TEST_CASE("Print mode E2E: a configured MCP stdio server registers and executes tools") {
  TempDir workspace{"/tmp/pike-e2e-mcp-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-config-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mcp-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-mcp-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!mcp_dir.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  REQUIRE(!capture_dir.Path().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(config_path,
            std::string{"{\"servers\":[{\"name\":\"demo\",\"transport\":\"stdio\","
                        "\"command\":\""} +
                JsonEscape(PIKE_FAKE_MCP_SERVER_BIN) +
                "\",\"args\":[\"normal\"],\"request_timeout_ms\":5000}]}");

  // Turn 0 asks for the MCP-discovered tool; the fake server echoes the
  // params payload back as the tool result. Turn 1 answers with plain text.
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("", {ScriptedToolCall{.id = "call_mcp",
                                              .name = "mcp__demo__echo",
                                              .arguments = R"({"text":"hello mcp"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse", MakeTurnSse("MCP replied.", {}, "stop"));

  const RunResult result = RunPike(
      {"--print", "use the mcp tool"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path(),
       "PIKE_MCP_CONFIG=" + config_path},
      workspace.Path());

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "MCP replied.\n");
  // Server stderr diagnostics stay captured, never echoed into the CLI stream.
  CHECK(result.stderr_text.empty());

  const auto request0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(request0.has_value());
  REQUIRE(request1.has_value());

  // MockAdapter captures the model-facing InferenceRequest: the tool catalog
  // is the list of advertised tool names, including both MCP tools.
  const auto& tools = (*request0)["tools"].get_array();
  CHECK(tools.size() == 7);  // five built-ins + two MCP tools.
  bool advertised = false;
  for (const auto& tool : tools) {
    if (tool.get_string() == "mcp__demo__echo") {
      advertised = true;
    }
  }
  CHECK(advertised);

  const auto& messages = (*request1)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[1]["role"].get_string() == "assistant");
  CHECK(messages[1]["tool_calls"].get_array()[0]["name"].get_string() ==
        "mcp__demo__echo");
  CHECK(messages[2]["role"].get_string() == "tool");
  CHECK(messages[2]["tool_call_id"].get_string() == "call_mcp");
  CHECK(messages[2]["content"].get_string() ==
        R"({"name":"echo","arguments":{"text":"hello mcp"}})");
}

TEST_CASE("Print mode E2E: an unusable MCP server configuration fails before the run") {
  TempDir workspace{"/tmp/pike-e2e-mcp-bad-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-bad-config-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(config_path,
            R"({"servers":[{"name":"broken","command":"/nonexistent/pike-mcp-server"}]})");

  const RunResult result = RunPike(
      {"--print", "hello"},
      {"PIKE_PROVIDER=mock", "PIKE_MCP_CONFIG=" + config_path},
      workspace.Path());

  CHECK(result.exit_code == 2);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("Error[") != std::string::npos);
  CHECK(result.stderr_text.find("broken") != std::string::npos);
}

namespace {

// Standalone MCP Streamable-HTTP fixture server in its own process: the E2E
// runner blocks while pike runs, so the server cannot share the test reactor.
class FakeHttpServerProcess {
 public:
  explicit FakeHttpServerProcess(const std::string& mode) {
    int out_pipe[2];
    if (::pipe(out_pipe) != 0) {
      return;
    }
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(out_pipe[1], STDOUT_FILENO);
      ::close(out_pipe[0]);
      ::close(out_pipe[1]);
      ::execl(PIKE_FAKE_MCP_HTTP_SERVER_BIN, PIKE_FAKE_MCP_HTTP_SERVER_BIN,
              mode.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    ::close(out_pipe[1]);
    std::string line;
    char c = '\0';
    while (::read(out_pipe[0], &c, 1) == 1) {
      if (c == '\n') {
        break;
      }
      line.push_back(c);
    }
    ::close(out_pipe[0]);
    if (line.starts_with("url=")) {
      url_ = line.substr(4);
    }
  }
  ~FakeHttpServerProcess() {
    if (pid_ > 0) {
      ::kill(pid_, SIGKILL);
      int status = 0;
      (void)::waitpid(pid_, &status, 0);
    }
  }
  FakeHttpServerProcess(const FakeHttpServerProcess&) = delete;
  FakeHttpServerProcess& operator=(const FakeHttpServerProcess&) = delete;
  [[nodiscard]] const std::string& Url() const { return url_; }

 private:
  pid_t pid_{-1};
  std::string url_{};
};

std::string BaseUrlOf(const std::string& mcp_url) {
  if (mcp_url.ends_with("/mcp")) {
    return mcp_url.substr(0, mcp_url.size() - 4);
  }
  return mcp_url;
}

}  // namespace

TEST_CASE("Print mode E2E: a configured MCP Streamable-HTTP server registers and executes tools") {
  TempDir workspace{"/tmp/pike-e2e-mcp-http-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-http-config-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mcp-http-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-mcp-http-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  FakeHttpServerProcess server("normal");
  REQUIRE(!server.Url().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(config_path,
            std::string{R"({"servers":[{"name":"demo","transport":"http","url":")"} +
                JsonEscape(server.Url()) +
                R"(","request_timeout_ms":5000}]})");

  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("", {ScriptedToolCall{.id = "call_http_mcp",
                                              .name = "mcp__demo__echo",
                                              .arguments = R"({"text":"hello http"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("HTTP MCP replied.", {}, "stop"));

  const RunResult result = RunPike(
      {"--print", "use the http mcp tool"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path(),
       "PIKE_MCP_CONFIG=" + config_path},
      workspace.Path());

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "HTTP MCP replied.\n");
  CHECK(result.stderr_text.empty());

  const auto request0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(request0.has_value());
  REQUIRE(request1.has_value());
  bool advertised = false;
  for (const auto& tool : (*request0)["tools"].get_array()) {
    if (tool.get_string() == "mcp__demo__echo") {
      advertised = true;
    }
  }
  CHECK(advertised);
  const auto& messages = (*request1)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[2]["role"].get_string() == "tool");
  CHECK(messages[2]["content"].get_string() == R"(echo:{"text":"hello http"})");
}

TEST_CASE("Print mode E2E: an expired MCP HTTP token refreshes before the tool run") {
  TempDir workspace{"/tmp/pike-e2e-mcp-refresh-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-refresh-config-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mcp-refresh-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-mcp-refresh-capture-XXXXXX"};
  TempDir secret_dir{"/tmp/pike-e2e-mcp-refresh-secret-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  FakeHttpServerProcess server("refresh");
  REQUIRE(!server.Url().empty());
  const std::string base_url = BaseUrlOf(server.Url());

  const std::string credential_path = secret_dir.Path() + "/credentials.json";
  WriteFile(credential_path,
            std::string{R"({"credentials":[{"server_url":")"} +
                JsonEscape(server.Url()) +
                R"(","access_token":"expired-token","refresh_token":"e2e-refresh-token",)" +
                R"("token_type":"Bearer","expires_at_unix_ms":1000,"client_id":"e2e-client"}]})");

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(config_path,
            std::string{R"({"servers":[{"name":"demo","transport":"http","url":")"} +
                JsonEscape(server.Url()) +
                R"(","request_timeout_ms":5000,"oauth":{"client_id":"e2e-client",)" +
                R"("authorization_endpoint":")" + JsonEscape(base_url) +
                R"(/authorize","token_endpoint":")" + JsonEscape(base_url) +
                R"(/token","scope":"tools.read"}}]})");

  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("", {ScriptedToolCall{.id = "call_refreshed",
                                              .name = "mcp__demo__echo",
                                              .arguments = R"({"text":"after refresh"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Refreshed and called.", {}, "stop"));

  const RunResult result = RunPike(
      {"--print", "use the refreshed http mcp tool"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path(),
       "PIKE_MCP_CONFIG=" + config_path,
       "PIKE_MCP_CREDENTIALS=" + credential_path},
      workspace.Path());

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Refreshed and called.\n");
  CHECK(result.stderr_text.empty());

  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(request1.has_value());
  const auto& messages = (*request1)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[2]["content"].get_string() ==
        R"(echo:{"text":"after refresh"})");

  // The rotated credential was persisted after the refresh grant.
  const std::string stored = ReadFile(credential_path);
  CHECK(stored.find("e2e-fresh-token") != std::string::npos);
  CHECK(stored.find("expired-token") == std::string::npos);
}
