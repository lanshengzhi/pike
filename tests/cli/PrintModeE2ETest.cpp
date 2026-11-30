#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include <array>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "PikeE2ERunner.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/support/ImageUtils.hpp"

using pike::test::RunPike;
using pike::test::RunPikeWithStreams;
using pike::test::RunResult;
using pike::test::RunStreamOptions;

namespace {

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

}  // namespace

TEST_CASE("Print mode E2E: PIKE_PROVIDER=mock pike -p writes the final reply") {
  const RunResult result =
      RunPike({"-p", "say hello"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE(
    "Print mode E2E: scripted structured error fails non-zero with a "
    "diagnostic trace") {
  const RunResult result = RunPike(
      {"-p", "trigger failure"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock rate limit hit",
       "PIKE_RECOVERY_MAX_RETRIES=0"});

  CHECK(result.exit_code == 1);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.starts_with(
      "Error[RateLimited] (sys_or_http=0): mock rate limit hit\n"));
}

TEST_CASE("Print mode E2E: PIKE_RECOVERY_MAX_RETRIES rejects invalid values") {
  const RunResult result = RunPike(
      {"-p", "hi"}, {"PIKE_PROVIDER=mock", "PIKE_RECOVERY_MAX_RETRIES=-1"});
  CHECK(result.exit_code == 2);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.starts_with(
      "Error[InvalidArgument] (sys_or_http=0): "
      "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer\n"));
}

TEST_CASE(
    "Print mode E2E: terminal error after partial text keeps stdout clean") {
  const RunResult result =
      RunPike({"-p", "partial failure"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
               "PIKE_MOCK_ERROR=UpstreamServerError:mock upstream 500"});

  CHECK(result.exit_code == 1);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.starts_with(
      "Error[UpstreamServerError] (sys_or_http=0, partial_output=true): "
      "mock upstream 500\n"));
}

TEST_CASE("Print mode E2E: provider selection is explicit") {
  SUBCASE("unsupported provider is rejected") {
    const RunResult result = RunPike({"-p", "hi"}, {"PIKE_PROVIDER=bogus"});
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("bogus") != std::string::npos);
    CHECK(result.stderr_text.find("PIKE_PROVIDER") != std::string::npos);
  }

  SUBCASE("explicit exec without a prompt is a usage error") {
    const RunResult result = RunPike({"-p"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text ==
          "Error: no prompt provided; pass prompt text, pipe stdin, or use "
          "--help\n");
  }

  SUBCASE("implicit non-TTY invocation without a prompt prints help") {
    const RunResult result = RunPike({}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text.find("Usage:") != std::string::npos);
    CHECK(result.stderr_text.empty());
  }

  SUBCASE("mock provider without a fixture streams the canned greeting") {
    const RunResult result = RunPike({"-p", "hi"}, {"PIKE_PROVIDER=mock"});
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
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
      "\"created\":1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":"
      "0,"
      "\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":"
      "null}]}\n\n";
  if (!text.empty()) {
    sse +=
        "data: "
        "{\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"content\":\"" +
        JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const ScriptedToolCall& call = calls[i];
    sse +=
        "data: "
        "{\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{\"tool_"
        "calls\":[{" +
        std::string{"\"index\":"} + std::to_string(i) + ",\"id\":\"" + call.id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + call.name +
        "\",\"arguments\":\"" + JsonEscape(call.arguments) +
        "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse += "data: [DONE]\n\n";
  sse +=
      "data: "
      "{\"id\":\"chatcmpl-e2e\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"" +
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

TEST_CASE(
    "Print mode E2E: mock multi-turn loop reads, edits, verifies, and feeds "
    "results back") {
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
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("Reading the note. ",
                  {ScriptedToolCall{.id = "call_read",
                                    .name = "read",
                                    .arguments = R"({"path":"note.txt"})"}},
                  "tool_calls"));
  WriteFile(
      script_dir.Path() + "/turn-1.sse",
      MakeTurnSse(
          "Editing. ",
          {ScriptedToolCall{
              .id = "call_edit",
              .name = "edit",
              .arguments =
                  R"({"path":"note.txt","edits":[{"old_text":"hello pike","new_text":"hello world"}]})"}},
          "tool_calls"));
  WriteFile(
      script_dir.Path() + "/turn-2.sse",
      MakeTurnSse(
          "Verifying. ",
          {ScriptedToolCall{
              .id = "call_verify",
              .name = "bash",
              .arguments = R"({"command":"grep -q 'hello world' note.txt"})"}},
          "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-3.sse",
            MakeTurnSse("Note fixed.", {}, "stop"));

  const RunResult result =
      RunPike({"-p", "please fix note.txt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()},
              workspace.Path());

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Note fixed.\n");
  CHECK(result.stderr_text.empty());
  CHECK(result.stdout_text.find("Reading the note.") == std::string::npos);
  CHECK(result.stdout_text.find("Editing.") == std::string::npos);
  CHECK(result.stdout_text.find("Verifying.") == std::string::npos);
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

  CHECK((*request0)["tools"].get_array().size() == 4);
  std::vector<std::string> advertised_tools;
  for (const auto& tool : (*request0)["tools"].get_array()) {
    advertised_tools.push_back(tool.get_string());
  }
  CHECK(advertised_tools ==
        std::vector<std::string>{"read", "bash", "edit", "write"});
  const std::string system_prompt = (*request0)["system"].get_string();
  CHECK(system_prompt.find("- read:") != std::string::npos);
  CHECK(system_prompt.find("- write:") != std::string::npos);
  CHECK(system_prompt.find("- edit:") != std::string::npos);
  CHECK(system_prompt.find("old_text") != std::string::npos);
  const auto& messages1 = (*request1)["messages"].get_array();
  REQUIRE(messages1.size() == 3);
  CHECK(messages1[0]["role"].get_string() == "user");
  CHECK(messages1[1]["role"].get_string() == "assistant");
  REQUIRE(messages1[1]["blocks"].is_array());
  bool saw_call_read = false;
  for (const auto& blk : messages1[1]["blocks"].get_array()) {
    if (blk.is_object() && blk.contains("type") &&
        blk["type"].get_string() == "tool_use" && blk.contains("id") &&
        blk["id"].get_string() == "call_read") {
      saw_call_read = true;
    }
  }
  CHECK(saw_call_read);
  CHECK(messages1[2]["role"].get_string() == "tool");
  CHECK(messages1[2]["tool_call_id"].get_string() == "call_read");
  CHECK(messages1[2]["content"].get_string() ==
        "File: note.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "hello pike\n");

  const auto& messages3 = (*request3)["messages"].get_array();
  REQUIRE(messages3.size() == 7);
  CHECK(messages3[2]["tool_call_id"].get_string() == "call_read");
  CHECK(messages3[2]["content"].get_string() ==
        "File: note.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "hello pike\n");
  CHECK(messages3[4]["tool_call_id"].get_string() == "call_edit");
  CHECK(messages3[4]["content"].get_string().starts_with("edited note.txt\n"));
  CHECK(messages3[4]["content"].get_string().find(
            "-hello pike\n+hello world\n") != std::string::npos);
  CHECK(messages3[6]["tool_call_id"].get_string() == "call_verify");
  CHECK(messages3[6]["content"].get_string().find("exit_code=0") !=
        std::string::npos);
}

TEST_CASE(
    "Print input: @files fold into the first prompt and empty input yields no "
    "prompts") {
  TempDir dir{"/tmp/pike-print-input-XXXXXX"};
  REQUIRE(!dir.Path().empty());
  const std::string first = dir.Path() + "/first.txt";
  const std::string second = dir.Path() + "/second.txt";
  WriteFile(first, "alpha content\n");
  WriteFile(second, "beta content");

  const std::vector<std::string> args{"@" + first, "first prompt", "@" + second,
                                      "second prompt"};
  const auto prompts = pike::cli::BuildPrintPrompts(args, "stdin context\n");
  REQUIRE(prompts.has_value());
  REQUIRE(prompts->size() == 2);
  CHECK((*prompts)[0].find("stdin context") == 0);
  CHECK((*prompts)[0].find("alpha content") != std::string::npos);
  CHECK((*prompts)[0].find("beta content") != std::string::npos);
  CHECK((*prompts)[0].find("first prompt") != std::string::npos);
  CHECK((*prompts)[1] == "second prompt");

  const auto empty = pike::cli::BuildPrintPrompts({}, " \n\t");
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  const std::vector<std::string> whitespace_prompt{" \n\t"};
  const auto whitespace = pike::cli::BuildPrintPrompts(whitespace_prompt, "");
  REQUIRE(whitespace.has_value());
  CHECK(whitespace->empty());

  const std::vector<std::string> missing{"@/nonexistent/pike-print-file"};
  const auto failed = pike::cli::BuildPrintPrompts(missing, "");
  REQUIRE(!failed.has_value());
  CHECK(failed.error().code == pike::ErrorCode::kIoError);
  CHECK(failed.error().message.find("pike-print-file") != std::string::npos);
}

TEST_CASE(
    "Print mode E2E: a prompt without exec selects print on non-TTY "
    "streams") {
  const RunResult result =
      RunPike({"say hello"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(result.stderr_text.empty());
}

TEST_CASE(
    "Print mode E2E: mixed TTY streams select print or help without blocking") {
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath()};

  SUBCASE("stdin TTY + stdout pipe with a prompt selects print") {
    RunStreamOptions options;
    options.stdin_tty = true;
    const RunResult result = RunPikeWithStreams({"say hello"}, env, options);
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
    CHECK(result.stderr_text.empty());
  }

  SUBCASE("explicit exec with a prompt ignores an interactive stdin") {
    RunStreamOptions options;
    options.stdin_tty = true;
    const RunResult result =
        RunPikeWithStreams({"-p", "say hello"}, env, options);
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
    CHECK(result.stderr_text.empty());
  }

  SUBCASE(
      "stdin pipe + stdout TTY with a prompt selects print and reads stdin") {
    TempDir capture_dir{"/tmp/pike-e2e-tty-capture-XXXXXX"};
    REQUIRE(!capture_dir.Path().empty());
    std::vector<std::string> capture_env = env;
    capture_env.push_back("PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path());

    RunStreamOptions options;
    options.stdout_tty = true;
    options.stdin_text = "piped context line\n";
    const RunResult result =
        RunPikeWithStreams({"summarize"}, capture_env, options);
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
    CHECK(result.stderr_text.empty());

    const auto request = ReadJsonFile(capture_dir.Path() + "/request-0.json");
    REQUIRE(request.has_value());
    CHECK((*request)["messages"].get_array()[0]["content"].get_string() ==
          "piped context line\nsummarize");
  }

  SUBCASE("stdin TTY + stdout pipe without a prompt prints help") {
    RunStreamOptions options;
    options.stdin_tty = true;
    const RunResult result = RunPikeWithStreams({}, env, options);
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text.find("Usage:") != std::string::npos);
    CHECK(result.stderr_text.empty());
  }

  SUBCASE("stdin pipe + stdout TTY without a prompt prints help") {
    RunStreamOptions options;
    options.stdout_tty = true;
    const RunResult result = RunPikeWithStreams({}, env, options);
    CHECK(result.exit_code == 0);
    CHECK(result.stdout_text.find("Usage:") != std::string::npos);
    CHECK(result.stderr_text.empty());
  }

  SUBCASE("explicit exec without input is a usage error on a TTY stdin") {
    RunStreamOptions options;
    options.stdin_tty = true;
    const RunResult result = RunPikeWithStreams({"-p"}, env, options);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text ==
          "Error: no prompt provided; pass prompt text, pipe stdin, or use "
          "--help\n");
  }
}

TEST_CASE(
    "Print mode E2E: explicit exec rejects empty and whitespace-only "
    "input") {
  const std::vector<std::string> env{"PIKE_PROVIDER=mock"};
  const std::string expected_error =
      "Error: no prompt provided; pass prompt text, pipe stdin, or use "
      "--help\n";

  SUBCASE("whitespace-only positional with empty stdin") {
    const RunResult result = RunPike({"-p", " \n\t "}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == expected_error);
  }

  SUBCASE("empty positional with whitespace-only stdin") {
    const RunResult result = RunPike({"-p", ""}, env, {}, " \n\t ");
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == expected_error);
  }

  SUBCASE("whitespace-only positional and whitespace-only stdin") {
    const RunResult result = RunPike({"-p", " \t"}, env, {}, "\n\t ");
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == expected_error);
  }

  SUBCASE("only an empty @file") {
    TempDir dir{"/tmp/pike-print-empty-file-XXXXXX"};
    REQUIRE(!dir.Path().empty());
    const std::string empty_file = dir.Path() + "/empty.txt";
    WriteFile(empty_file, "");
    const RunResult result = RunPike({"-p", "@" + empty_file}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == expected_error);
  }
}

TEST_CASE("Print mode E2E: piped stdin prefixes the first prompt") {
  TempDir capture_dir{"/tmp/pike-e2e-stdin-capture-XXXXXX"};
  REQUIRE(!capture_dir.Path().empty());

  const RunResult result = RunPike(
      {"summarize the change"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()}, {},
      "piped context line\n");

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "Hello from the pike mock adapter.\n");
  CHECK(result.stderr_text.empty());
  const auto request = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  REQUIRE(request.has_value());
  const auto& messages = (*request)["messages"].get_array();
  REQUIRE(!messages.empty());
  const std::string prompt = messages[0]["content"].get_string();
  CHECK(prompt.find("piped context line") != std::string::npos);
  CHECK(prompt.find("summarize the change") != std::string::npos);
}

TEST_CASE(
    "Print mode E2E: multiple prompts run in order and only the final answer "
    "is printed") {
  TempDir workspace{"/tmp/pike-e2e-multi-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-multi-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-multi-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  REQUIRE(!capture_dir.Path().empty());

  WriteFile(workspace.Path() + "/one.txt", "one file body\n");
  WriteFile(workspace.Path() + "/two.txt", "two file body\n");
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("first answer", {}, "stop"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("second answer", {}, "stop"));

  const RunResult result = RunPike(
      {"-p", "@one.txt", "@two.txt", "first prompt", "--", "second prompt"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
       "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()},
      workspace.Path(), "piped context line\n");

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "second answer\n");
  CHECK(result.stdout_text.find("first answer") == std::string::npos);
  CHECK(result.stderr_text.empty());

  const auto request0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(request0.has_value());
  REQUIRE(request1.has_value());
  const std::string first_prompt =
      (*request0)["messages"].get_array()[0]["content"].get_string();
  CHECK(first_prompt ==
        "piped context line\n"
        "<file name=\"one.txt\">\n"
        "one file body\n"
        "</file>\n"
        "<file name=\"two.txt\">\n"
        "two file body\n"
        "</file>\n"
        "first prompt");

  const auto& second_messages = (*request1)["messages"].get_array();
  REQUIRE(second_messages.size() == 3);
  CHECK(second_messages[1]["content"].get_string() == "first answer");
  CHECK(second_messages[2]["content"].get_string() == "second prompt");
}

TEST_CASE(
    "Print mode E2E: empty piped stdin with multiple prompts runs every "
    "prompt") {
  TempDir script_dir{"/tmp/pike-e2e-empty-stdin-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-empty-stdin-capture-XXXXXX"};
  REQUIRE(!script_dir.Path().empty());
  REQUIRE(!capture_dir.Path().empty());
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("first answer", {}, "stop"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("second answer", {}, "stop"));

  const RunResult result =
      RunPike({"-p", "first prompt", "second prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()},
              {}, "");

  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "second answer\n");
  CHECK(result.stderr_text.empty());

  const auto request0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto request1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(request0.has_value());
  REQUIRE(request1.has_value());
  const auto& first_messages = (*request0)["messages"].get_array();
  REQUIRE(first_messages.size() == 1);
  CHECK(first_messages[0]["content"].get_string() == "first prompt");
  const auto& second_messages = (*request1)["messages"].get_array();
  REQUIRE(second_messages.size() == 3);
  CHECK(second_messages[1]["content"].get_string() == "first answer");
  CHECK(second_messages[2]["content"].get_string() == "second prompt");
}

TEST_CASE(
    "Print mode E2E: a length-truncated final answer still prints its text and "
    "exits non-zero") {
  TempDir workspace{"/tmp/pike-e2e-length-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-length-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("partial answer", {}, "length"));

  const RunResult result =
      RunPike({"-p", "truncate the answer"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path()},
              workspace.Path());

  CHECK(result.exit_code == 1);
  CHECK(result.stdout_text == "partial answer\n");
  CHECK(result.stderr_text ==
        "Warning: response truncated: the model reached its output token "
        "limit (finish reason: length)\n");
}

TEST_CASE("Print mode E2E: @file read failures are usage errors on stderr") {
  const RunResult result = RunPike(
      {"-p", "@/nonexistent/pike-e2e-file", "explain"}, {"PIKE_PROVIDER=mock"});

  CHECK(result.exit_code == 2);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("pike-e2e-file") != std::string::npos);
}

TEST_CASE(
    "Print mode E2E: an aborted/error final answer is non-zero with no stdout "
    "text") {
  // A run that ends aborted exits non-zero, and the stderr line is the
  // outcome detail rather than an Error[..] failure report (ADR-0003).
  const RunResult result = RunPike(
      {"-p", "abort this"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:mock stream aborted",
       "PIKE_RECOVERY_MAX_RETRIES=0"});

  CHECK(result.exit_code == 1);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.starts_with("mock stream aborted\n"));

  // A real provider failure keeps the structured failure report.
  const RunResult failed = RunPike(
      {"-p", "fail this"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock rate limit",
       "PIKE_RECOVERY_MAX_RETRIES=0"});
  CHECK(failed.exit_code == 1);
  CHECK(failed.stdout_text.empty());
  CHECK(failed.stderr_text.starts_with(
      "Error[RateLimited] (sys_or_http=0): mock rate limit\n"));
}

TEST_CASE(
    "Print mode E2E: session flag validation precedence over prompt input") {
  const std::vector<std::string> env{"PIKE_PROVIDER=mock"};
  const std::string no_prompt =
      "Error: no prompt provided; pass prompt text, pipe stdin, or use "
      "--help\n";

  SUBCASE("conflicting --fork and --session wins over an unreadable @file") {
    const RunResult result = RunPike({"-p", "--fork", "s-a", "--session", "s-b",
                                      "@/nonexistent/pike-priority", "prompt"},
                                     env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text ==
          "Error: --fork cannot be combined with --session\n");
  }

  SUBCASE("--resume in non-TTY exec mode fails before reading @files") {
    const RunResult result = RunPike(
        {"-p", "--resume", "@/nonexistent/pike-priority", "prompt"}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(
        result.stderr_text.find("--resume requires an interactive terminal") !=
        std::string::npos);
  }

  SUBCASE("missing input is reported before opening the target session") {
    const RunResult result = RunPike({"-p", "--session", "s-missing"}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == no_prompt);
    CHECK(result.stderr_text.find("does not exist") == std::string::npos);
  }

  SUBCASE("whitespace-only input is reported before opening the session") {
    const RunResult result =
        RunPike({"-p", "--session", "s-missing", " \n\t "}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text == no_prompt);
    CHECK(result.stderr_text.find("does not exist") == std::string::npos);
  }

  SUBCASE("an unreadable @file is reported before opening the session") {
    const RunResult result = RunPike({"-p", "--session", "s-missing",
                                      "@/nonexistent/pike-priority", "prompt"},
                                     env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.starts_with(
        "Error[IoError] (sys_or_http=0): cannot read @file "
        "'/nonexistent/pike-priority': "));
    CHECK(result.stderr_text.find("pike-priority") != std::string::npos);
  }

  SUBCASE("implicit non-TTY --session without a prompt asks for '-p'") {
    const RunResult result = RunPike({"--session", "s-missing", " \n\t "}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("requires '-p' or a prompt") !=
          std::string::npos);
  }

  SUBCASE("a prompt selects auto print so --session need not repeat '-p'") {
    const RunResult result = RunPike({"--session", "s-missing", "hello"}, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.find("Error[NotFound]") != std::string::npos);
    CHECK(result.stderr_text.find("requires '-p'") == std::string::npos);
  }
}

TEST_CASE(
    "Print mode E2E: a configured MCP stdio server registers and executes "
    "tools") {
  TempDir workspace{"/tmp/pike-e2e-mcp-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-config-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mcp-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-mcp-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!mcp_dir.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  REQUIRE(!capture_dir.Path().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(
      config_path,
      std::string{"{\"mcp_servers\":{\"demo\":{\"command\":\""} +
          JsonEscape(PIKE_FAKE_MCP_SERVER_BIN) +
          "\",\"args\":[\"normal\"],\"exposure\":\"direct\",\"timeout\":5}}}");

  // Turn 0 asks for the MCP-discovered tool; the fake server echoes the
  // params payload back as the tool result. Turn 1 answers with plain text.
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("",
                  {ScriptedToolCall{.id = "call_mcp",
                                    .name = "mcp__demo__echo",
                                    .arguments = R"({"text":"hello mcp"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("MCP replied.", {}, "stop"));

  const RunResult result =
      RunPike({"-p", "use the mcp tool"},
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
  // is the list of advertised tool names, including both direct MCP tools.
  const auto& tools = (*request0)["tools"].get_array();
  bool advertised_read = false;
  bool advertised_echo = false;
  bool advertised_fail = false;
  for (const auto& tool : tools) {
    const std::string& name = tool.get_string();
    advertised_read = advertised_read || name == "read";
    advertised_echo = advertised_echo || name == "mcp__demo__echo";
    advertised_fail = advertised_fail || name == "mcp__demo__fail_tool";
  }
  CHECK(advertised_read);
  CHECK(advertised_echo);
  CHECK(advertised_fail);

  const auto& messages = (*request1)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[1]["role"].get_string() == "assistant");
  REQUIRE(messages[1]["blocks"].is_array());
  bool saw_mcp_echo = false;
  for (const auto& blk : messages[1]["blocks"].get_array()) {
    if (blk.is_object() && blk.contains("type") &&
        blk["type"].get_string() == "tool_use" && blk.contains("name") &&
        blk["name"].get_string() == "mcp__demo__echo") {
      saw_mcp_echo = true;
    }
  }
  CHECK(saw_mcp_echo);
  CHECK(messages[2]["role"].get_string() == "tool");
  CHECK(messages[2]["tool_call_id"].get_string() == "call_mcp");
  CHECK(messages[2]["content"].get_string() ==
        R"({"name":"echo","arguments":{"text":"hello mcp"}})");
}

TEST_CASE(
    "Print mode E2E: an unusable MCP server configuration fails before the "
    "run") {
  TempDir workspace{"/tmp/pike-e2e-mcp-bad-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-bad-config-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(
      config_path,
      R"({"mcp_servers":{"broken":{"command":"/nonexistent/pike-mcp-server"}}})");

  const RunResult result = RunPike(
      {"-p", "hello"}, {"PIKE_PROVIDER=mock", "PIKE_MCP_CONFIG=" + config_path},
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

TEST_CASE(
    "Print mode E2E: a configured MCP Streamable-HTTP server registers and "
    "executes tools") {
  TempDir workspace{"/tmp/pike-e2e-mcp-http-workspace-XXXXXX"};
  TempDir mcp_dir{"/tmp/pike-e2e-mcp-http-config-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-mcp-http-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-mcp-http-capture-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  FakeHttpServerProcess server("normal");
  REQUIRE(!server.Url().empty());

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(config_path,
            std::string{R"({"mcp_servers":{"demo":{"type":"http","url":")"} +
                JsonEscape(server.Url()) +
                R"(","exposure":"direct","timeout":5}}})");

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("",
                  {ScriptedToolCall{.id = "call_http_mcp",
                                    .name = "mcp__demo__echo",
                                    .arguments = R"({"text":"hello http"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("HTTP MCP replied.", {}, "stop"));

  const RunResult result =
      RunPike({"-p", "use the http mcp tool"},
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

TEST_CASE(
    "Print mode E2E: an expired MCP HTTP token refreshes before the tool run") {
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
  WriteFile(
      credential_path,
      std::string{R"({"credentials":[{"server_url":")"} +
          JsonEscape(server.Url()) +
          R"(","access_token":"expired-token","refresh_token":"e2e-refresh-token",)" +
          R"("token_type":"Bearer","expires_at_unix_ms":1000,"client_id":"e2e-client"}]})");

  const std::string config_path = mcp_dir.Path() + "/mcp.json";
  WriteFile(
      config_path,
      std::string{R"({"mcp_servers":{"demo":{"type":"http","url":")"} +
          JsonEscape(server.Url()) +
          R"(","exposure":"direct","timeout":5,"oauth":{"client_id":"e2e-client",)" +
          R"("authorization_endpoint":")" + JsonEscape(base_url) +
          R"(/authorize","token_endpoint":")" + JsonEscape(base_url) +
          R"(/token","scope":"tools.read"}}}})");

  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse(
                "",
                {ScriptedToolCall{.id = "call_refreshed",
                                  .name = "mcp__demo__echo",
                                  .arguments = R"({"text":"after refresh"})"}},
                "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Refreshed and called.", {}, "stop"));

  const RunResult result =
      RunPike({"-p", "use the refreshed http mcp tool"},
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

TEST_CASE(
    "Print mode E2E: Project Trust, Context Files, Skills, Prompt Templates, "
    "and CLI overrides") {
  TempDir root{"/tmp/pike-e2e-phase4-XXXXXX"};
  REQUIRE(!root.Path().empty());
  const std::string agent_dir = root.Path() + "/agent";
  const std::string workspace = root.Path() + "/workspace";
  const std::string capture_untrusted = root.Path() + "/cap-untrusted";
  const std::string capture_trusted = root.Path() + "/cap-trusted";
  const std::string capture_flags = root.Path() + "/cap-flags";
  std::error_code ec;
  std::filesystem::create_directories(workspace + "/.pike/skills/proj-s", ec);
  std::filesystem::create_directories(workspace + "/.pike/prompts", ec);
  std::filesystem::create_directories(agent_dir + "/skills/user-s", ec);
  std::filesystem::create_directories(capture_untrusted, ec);
  std::filesystem::create_directories(capture_trusted, ec);
  std::filesystem::create_directories(capture_flags, ec);

  WriteFile(workspace + "/AGENTS.md", "WORKSPACE_CONTEXT_MARKER");
  WriteFile(workspace + "/.pike/APPEND_SYSTEM.md", "PROJECT_APPEND_MARKER");
  WriteFile(workspace + "/.pike/skills/proj-s/SKILL.md",
            "---\ndescription: Project skill marker\n---\nSkill details.");
  WriteFile(workspace + "/.pike/prompts/hello.md",
            "TEMPLATE_GREETING:$1:${2:-default}");
  WriteFile(agent_dir + "/skills/user-s/SKILL.md",
            "---\ndescription: User skill marker\n---\nUser skill details.");

  // 1. Untrusted run: Context File + user skill load; project append, project
  //    skill, and project prompt template are gated off.
  {
    const RunResult res = RunPike(
        {"-p", "/hello world"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "PIKE_MOCK_CAPTURE_DIR=" + capture_untrusted,
         "PIKE_CONFIG_DIR=" + agent_dir, "HOME=" + root.Path() + "/home"},
        workspace);
    CHECK(res.exit_code == 0);
    const auto req = ReadJsonFile(capture_untrusted + "/request-0.json");
    REQUIRE(req.has_value());
    const std::string sys = (*req)["system"].get_string();
    CHECK(sys.find("WORKSPACE_CONTEXT_MARKER") != std::string::npos);
    CHECK(sys.find("user-s") != std::string::npos);
    CHECK(sys.find("PROJECT_APPEND_MARKER") == std::string::npos);
    CHECK(sys.find("proj-s") == std::string::npos);
    // Project prompt template was not loaded -> literal "/hello world".
    const auto& msgs = (*req)["messages"].get_array();
    REQUIRE(msgs.size() == 1);
    CHECK(msgs[0]["content"].get_string() == "/hello world");
  }

  // 2. Trusted via --approve (-a): unlocks project append, project skill, and
  //    project prompt template expansion.
  {
    const RunResult res = RunPike(
        {"-p", "-a", "/hello world"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "PIKE_MOCK_CAPTURE_DIR=" + capture_trusted,
         "PIKE_CONFIG_DIR=" + agent_dir, "HOME=" + root.Path() + "/home"},
        workspace);
    CHECK(res.exit_code == 0);
    const auto req = ReadJsonFile(capture_trusted + "/request-0.json");
    REQUIRE(req.has_value());
    const std::string sys = (*req)["system"].get_string();
    CHECK(sys.find("WORKSPACE_CONTEXT_MARKER") != std::string::npos);
    CHECK(sys.find("PROJECT_APPEND_MARKER") != std::string::npos);
    CHECK(sys.find("proj-s") != std::string::npos);
    const auto& msgs = (*req)["messages"].get_array();
    REQUIRE(msgs.size() == 1);
    CHECK(msgs[0]["content"].get_string() == "TEMPLATE_GREETING:world:default");
  }

  // 3. Explicit CLI overrides: --system-prompt, --append-system-prompt, -nc,
  //    -ns, -np, --prompt-template.
  const std::string extra_tmpl = root.Path() + "/extra.md";
  WriteFile(extra_tmpl, "EXTRA_TMPL:$1");
  {
    const RunResult res = RunPike(
        {"-p", "-a", "-nc", "-ns", "-np", "--system-prompt",
         "CUSTOM_SYS_MARKER", "--append-system-prompt", "CLI_APPEND_1",
         "--append-system-prompt", "CLI_APPEND_2", "--prompt-template",
         extra_tmpl, "/extra value"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
         "PIKE_MOCK_CAPTURE_DIR=" + capture_flags,
         "PIKE_CONFIG_DIR=" + agent_dir, "HOME=" + root.Path() + "/home"},
        workspace);
    CHECK(res.exit_code == 0);
    const auto req = ReadJsonFile(capture_flags + "/request-0.json");
    REQUIRE(req.has_value());
    const std::string sys = (*req)["system"].get_string();
    CHECK(sys.find("CUSTOM_SYS_MARKER") != std::string::npos);
    CHECK(sys.find("CLI_APPEND_1") != std::string::npos);
    CHECK(sys.find("CLI_APPEND_2") != std::string::npos);
    CHECK(sys.find("WORKSPACE_CONTEXT_MARKER") == std::string::npos);
    CHECK(sys.find("user-s") == std::string::npos);
    CHECK(sys.find("proj-s") == std::string::npos);
    const auto& msgs = (*req)["messages"].get_array();
    REQUIRE(msgs.size() == 1);
    CHECK(msgs[0]["content"].get_string() == "EXTRA_TMPL:value");
  }
}

TEST_CASE(
    "Print mode E2E: startup exports AI_AGENT/PIKE_CODING_AGENT and honors "
    "--tools and --no-mcp") {
  TempDir workspace{"/tmp/pike-e2e-p5-ws-XXXXXX"};
  TempDir script_dir{"/tmp/pike-e2e-p5-script-XXXXXX"};
  TempDir capture_dir{"/tmp/pike-e2e-p5-cap-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse(
          "",
          {ScriptedToolCall{
              .id = "c_env",
              .name = "bash",
              .arguments =
                  R"({"command":"printf '%s|%s' \"$AI_AGENT\" \"$PIKE_CODING_AGENT\""})"}},
          "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Env checked.", {}, "stop"));

  const RunResult res =
      RunPike({"-p", "--no-mcp", "--tools", "+grep,-write", "check env"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
               "PIKE_MOCK_CAPTURE_DIR=" + capture_dir.Path()},
              workspace.Path());

  CHECK(res.exit_code == 0);
  CHECK(res.stdout_text == "Env checked.\n");
  const auto req0 = ReadJsonFile(capture_dir.Path() + "/request-0.json");
  const auto req1 = ReadJsonFile(capture_dir.Path() + "/request-1.json");
  REQUIRE(req0.has_value());
  REQUIRE(req1.has_value());

  std::vector<std::string> tools;
  for (const auto& t : (*req0)["tools"].get_array()) {
    tools.push_back(t.get_string());
  }
  CHECK(tools == std::vector<std::string>{"read", "bash", "edit", "grep"});
  CHECK((*req1)["messages"].get_array()[2]["content"].get_string().find(
            "pike|true") != std::string::npos);
}

TEST_CASE(
    "Print mode E2E: 'pike --mode json' emits session header and JSONL agent "
    "events") {
  auto parse_lines = [](const std::string& text) {
    std::vector<glz::generic> docs;
    std::size_t pos = 0;
    while (pos < text.size()) {
      const std::size_t nl = text.find('\n', pos);
      const std::string line = nl == std::string::npos
                                   ? text.substr(pos)
                                   : text.substr(pos, nl - pos);
      pos = nl == std::string::npos ? text.size() : nl + 1;
      if (line.empty()) {
        continue;
      }
      glz::generic doc{};
      INFO("line=" << line);
      REQUIRE(!glz::read_json(doc, line));
      docs.push_back(std::move(doc));
    }
    return docs;
  };

  SUBCASE(
      "--no-session omits session header and emits full agent event stream") {
    const RunResult res =
        RunPike({"--no-session", "--mode", "json", "say hello"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());
    const auto docs = parse_lines(res.stdout_text);
    REQUIRE(docs.size() >= 6);
    CHECK(docs[0]["type"].get_string() != "session");

    bool saw_agent_start = false;
    bool saw_turn_start = false;
    bool saw_pending_start = false;
    bool saw_entry_appended = false;
    std::string accumulated_delta;
    bool saw_turn_end = false;
    bool saw_agent_end = false;
    bool saw_agent_settled = false;
    for (const glz::generic& doc : docs) {
      const std::string& type = doc["type"].get_string();
      if (type == "agent_start") {
        saw_agent_start = true;
      } else if (type == "turn_start") {
        saw_turn_start = true;
      } else if (type == "entry_appended") {
        saw_entry_appended = true;
      } else if (type == "message_start") {
        const auto& msg = doc["message"].get_object();
        if (msg.at("role").get_string() == "assistant" &&
            msg.at("stopReason").get_string() == "pending") {
          saw_pending_start = true;
        }
      } else if (type == "message_update") {
        const auto& obj = doc.get_object();
        const auto it = obj.find("assistantMessageEvent");
        if (it != obj.end() && it->second.is_object() &&
            it->second["type"].get_string() == "text_delta") {
          accumulated_delta += it->second["delta"].get_string();
        }
      } else if (type == "turn_end") {
        saw_turn_end = true;
      } else if (type == "agent_end") {
        saw_agent_end = true;
      } else if (type == "agent_settled") {
        saw_agent_settled = true;
      }
    }
    CHECK(saw_agent_start);
    CHECK(saw_turn_start);
    CHECK(saw_pending_start);
    CHECK(saw_entry_appended);
    CHECK(accumulated_delta.find("Hello, world") != std::string::npos);
    CHECK(saw_turn_end);
    CHECK(saw_agent_end);
    CHECK(saw_agent_settled);
  }

  SUBCASE("persisted session emits v3 session header as line 1") {
    const RunResult res =
        RunPike({"--mode", "json", "say hello"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());
    const auto docs = parse_lines(res.stdout_text);
    REQUIRE(docs.size() >= 7);
    CHECK(docs[0]["type"].get_string() == "session");
    CHECK(docs[0]["version"].get_number() == 3.0);
    CHECK_FALSE(docs[0]["id"].get_string().empty());
    CHECK_FALSE(docs[0]["cwd"].get_string().empty());
  }

  SUBCASE(
      "tool-call turn emits toolcall_start/delta/end, tool_execution_*, and "
      "toolResult events") {
    TempDir workspace{"/tmp/pike-json-tool-ws-XXXXXX"};
    TempDir script_dir{"/tmp/pike-json-tool-sse-XXXXXX"};
    REQUIRE(!workspace.Path().empty());
    REQUIRE(!script_dir.Path().empty());
    WriteFile(workspace.Path() + "/hello.txt", "json-tool-payload\n");
    WriteFile(
        script_dir.Path() + "/turn-0.sse",
        MakeTurnSse("Checking file.",
                    {ScriptedToolCall{.id = "tc_read_1",
                                      .name = "read",
                                      .arguments = R"({"path":"hello.txt"})"}},
                    "tool_calls"));
    WriteFile(script_dir.Path() + "/turn-1.sse",
              MakeTurnSse("Done reading.", {}, "stop"));

    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "read hello.txt"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path()},
        workspace.Path());
    CHECK(res.exit_code == 0);
    CHECK(res.stderr_text.empty());
    const auto docs = parse_lines(res.stdout_text);

    bool saw_tc_start = false;
    bool saw_tc_delta = false;
    bool saw_tc_end = false;
    bool saw_exec_start = false;
    bool saw_exec_end = false;
    bool saw_tool_result_msg = false;
    bool saw_settled = false;
    for (const glz::generic& doc : docs) {
      const std::string& type = doc["type"].get_string();
      if (type == "message_update") {
        const auto& ame = doc["assistantMessageEvent"];
        const std::string& atype = ame["type"].get_string();
        if (atype == "toolcall_start" &&
            ame["id"].get_string() == "tc_read_1" &&
            ame["toolName"].get_string() == "read") {
          saw_tc_start = true;
        } else if (atype == "toolcall_delta" &&
                   ame["delta"].get_string().find("hello.txt") !=
                       std::string::npos) {
          saw_tc_delta = true;
        } else if (atype == "toolcall_end" &&
                   ame["toolCall"]["id"].get_string() == "tc_read_1" &&
                   ame["toolCall"]["name"].get_string() == "read") {
          saw_tc_end = true;
        }
      } else if (type == "tool_execution_start" &&
                 doc["toolCallId"].get_string() == "tc_read_1" &&
                 doc["toolName"].get_string() == "read") {
        saw_exec_start = true;
      } else if (type == "tool_execution_end" &&
                 doc["toolCallId"].get_string() == "tc_read_1" &&
                 !doc["isError"].get_boolean()) {
        saw_exec_end = true;
      } else if (type == "message_end" &&
                 doc["message"]["role"].get_string() == "toolResult" &&
                 doc["message"]["toolCallId"].get_string() == "tc_read_1") {
        saw_tool_result_msg = true;
      } else if (type == "agent_settled") {
        saw_settled = true;
      }
    }
    CHECK(saw_tc_start);
    CHECK(saw_tc_delta);
    CHECK(saw_tc_end);
    CHECK(saw_exec_start);
    CHECK(saw_exec_end);
    CHECK(saw_tool_result_msg);
    CHECK(saw_settled);
  }

  SUBCASE("terminal error still reports diagnostic detail on stderr") {
    const RunResult res = RunPike(
        {"--no-session", "--mode", "json", "fail please"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:json mode failure",
         "PIKE_RECOVERY_MAX_RETRIES=0"});
    CHECK(res.exit_code == 1);
    CHECK(res.stderr_text.find("json mode failure") != std::string::npos);
  }
}

TEST_CASE(
    "JSON mode E2E: read text and image expose body-free structured details") {
  TempDir workspace{"/tmp/pike-json-read-det-ws-XXXXXX"};
  TempDir script_dir{"/tmp/pike-json-read-det-sse-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());

  const std::string text_path = workspace.Path() + "/hello.txt";
  WriteFile(text_path, "unique-json-body-secret\nline-two\nline-three\n");

  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  const std::string png_path = workspace.Path() + "/dot.png";
  WriteFile(png_path, png_bytes);
  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
      png_bytes.size()});

  constexpr std::int64_t kExactSec = 1'795'846'752LL;
  constexpr std::int64_t kExactNsec = 123'456'789LL;
  const std::array<timespec, 2> exact_times{
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
  };
  REQUIRE(::utimensat(AT_FDCWD, text_path.c_str(), exact_times.data(), 0) == 0);
  REQUIRE(::utimensat(AT_FDCWD, png_path.c_str(), exact_times.data(), 0) == 0);

  struct stat text_st{};
  REQUIRE(::stat(text_path.c_str(), &text_st) == 0);
  const std::int64_t expected_text_mtime_ns =
      static_cast<std::int64_t>(text_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(text_st.st_mtim.tv_nsec);

  struct stat png_st{};
  REQUIRE(::stat(png_path.c_str(), &png_st) == 0);
  const std::int64_t expected_png_mtime_ns =
      static_cast<std::int64_t>(png_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(png_st.st_mtim.tv_nsec);

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse(
          "Reading text and image.",
          {ScriptedToolCall{.id = "tc_txt",
                            .name = "read",
                            .arguments = R"({"path":"hello.txt","limit":2})"},
           ScriptedToolCall{.id = "tc_img",
                            .name = "read",
                            .arguments = R"({"path":"dot.png"})"}},
          "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("All read.", {}, "stop"));

  const RunResult res = RunPike(
      {"--no-session", "--mode", "json", "read both"},
      {"PIKE_PROVIDER=mock",
       R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
       "PIKE_MOCK_SSE_DIR=" + script_dir.Path()},
      workspace.Path());
  INFO("stderr=" << res.stderr_text);
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.empty());

  auto check_text_details = [&](const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK(serialized.find("unique-json-body-secret") == std::string::npos);
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["page_stop"].get_string() == "line_limit_reached");
    CHECK(det["page_hash"].get_string().size() == 16U);
    CHECK(det["mutated_during_read"].get_boolean() == false);
    CHECK(det["file_identity"]["dev"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_dev));
    CHECK(det["file_identity"]["ino"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_ino));
    CHECK(det["file_identity"]["size"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_size));
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_text_mtime_ns);
  };

  auto check_img_details = [&](const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK_FALSE(det.contains("data"));
    CHECK(serialized.find(png_b64) == std::string::npos);
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["mutated_during_read"].get_boolean() == false);
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_png_mtime_ns);
    CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
    CHECK(det["image_meta"]["width"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["height"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["byte_size"].as<std::uint64_t>() ==
          png_bytes.size());
    CHECK(det["page_hash"].get_string().size() == 16U);
  };

  bool saw_txt_exec_end = false;
  bool saw_img_exec_end = false;
  bool saw_txt_msg_end = false;
  bool saw_img_msg_end = false;

  std::size_t pos = 0;
  while (pos < res.stdout_text.size()) {
    const std::size_t nl = res.stdout_text.find('\n', pos);
    const std::string line = nl == std::string::npos
                                 ? res.stdout_text.substr(pos)
                                 : res.stdout_text.substr(pos, nl - pos);
    pos = nl == std::string::npos ? res.stdout_text.size() : nl + 1;
    if (line.empty()) {
      continue;
    }
    glz::generic_u64 doc{};
    REQUIRE(!glz::read_json(doc, line));
    const std::string& type = doc["type"].get_string();
    if (type == "tool_execution_end") {
      const std::string& call_id = doc["toolCallId"].get_string();
      CHECK_FALSE(doc["isError"].get_boolean());
      if (call_id == "tc_txt") {
        saw_txt_exec_end = true;
        check_text_details(doc["result"]["details"]);
      } else if (call_id == "tc_img") {
        saw_img_exec_end = true;
        check_img_details(doc["result"]["details"]);
      }
    } else if (type == "message_end" &&
               doc["message"]["role"].get_string() == "toolResult") {
      const std::string& call_id = doc["message"]["toolCallId"].get_string();
      if (call_id == "tc_txt") {
        saw_txt_msg_end = true;
        check_text_details(doc["message"]["details"]);
      } else if (call_id == "tc_img") {
        saw_img_msg_end = true;
        check_img_details(doc["message"]["details"]);
      }
    }
  }
  CHECK(saw_txt_exec_end);
  CHECK(saw_img_exec_end);
  CHECK(saw_txt_msg_end);
  CHECK(saw_img_msg_end);
}

TEST_CASE(
    "JSON mode E2E: truncated, UTF-16 BOM CRLF, and lossy reads emit "
    "next_read and encoding metadata in details") {
  TempDir workspace{"/tmp/pike-json-read-enc-ws-XXXXXX"};
  TempDir script_dir{"/tmp/pike-json-read-enc-sse-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());

  std::string budget_doc;
  budget_doc.reserve(60U * 1001U);
  for (int i = 0; i < 60; ++i) {
    budget_doc += "JSONMODE-SECRET-";
    budget_doc.append(984U, 'q');
    budget_doc.push_back('\n');
  }
  WriteFile(workspace.Path() + "/long_line.txt", budget_doc);

  const std::string u16_ascii = "U16JSONMODE\r\nline2\r\nline3\r\n";
  std::string u16_bytes;
  u16_bytes.reserve(2U + u16_ascii.size() * 2U);
  u16_bytes.push_back(static_cast<char>(0xFFU));
  u16_bytes.push_back(static_cast<char>(0xFEU));
  for (const char ch : u16_ascii) {
    u16_bytes.push_back(ch);
    u16_bytes.push_back('\0');
  }
  WriteFile(workspace.Path() + "/win_u16.txt", u16_bytes);

  std::string lossy_bytes =
      "\xEF\xBB\xBF"
      "LOSSYJSONMODE caf";
  lossy_bytes.push_back(static_cast<char>(0xE9U));
  lossy_bytes += "\r\nsecond\n";
  WriteFile(workspace.Path() + "/lossy_mixed.txt", lossy_bytes);

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse(
          "Reading files.",
          {ScriptedToolCall{.id = "jm_trunc",
                            .name = "read",
                            .arguments = R"({"path":"long_line.txt"})"},
           ScriptedToolCall{.id = "jm_u16",
                            .name = "read",
                            .arguments = R"({"path":"win_u16.txt","limit":2})"},
           ScriptedToolCall{.id = "jm_lossy",
                            .name = "read",
                            .arguments = R"({"path":"lossy_mixed.txt"})"}},
          "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Done.", {}, "stop"));

  const RunResult res =
      RunPike({"--no-session", "--mode", "json", "read all"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path()},
              workspace.Path());
  INFO("stderr=" << res.stderr_text);
  CHECK(res.exit_code == 0);
  CHECK(res.stderr_text.empty());

  auto verify_details = [](const std::string& call_id,
                           const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK(serialized.find("JSONMODE-SECRET-") == std::string::npos);
    CHECK(serialized.find("U16JSONMODE") == std::string::npos);
    CHECK(serialized.find("LOSSYJSONMODE") == std::string::npos);
    if (call_id == "jm_trunc") {
      CHECK(det["page_stop"].get_string() == "budget_exhausted");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "lf");
      CHECK(det["bom"].get_boolean() == false);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "long_line.txt");
      CHECK(det["next_read"]["offset"].as<std::int64_t>() == 50);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 2000U);
    } else if (call_id == "jm_u16") {
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      CHECK(det["encoding"].get_string() == "utf-16le");
      CHECK(det["line_endings"].get_string() == "crlf");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "win_u16.txt");
      CHECK(det["next_read"]["offset"].as<std::int64_t>() == 3);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 2U);
    } else if (call_id == "jm_lossy") {
      CHECK(det["page_stop"].get_string() == "end_of_file");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "mixed");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == true);
      CHECK_FALSE(det.contains("next_read"));
    }
  };

  std::unordered_set<std::string> exec_end_ids;
  std::unordered_set<std::string> msg_end_ids;
  std::size_t pos = 0;
  while (pos < res.stdout_text.size()) {
    const std::size_t nl = res.stdout_text.find('\n', pos);
    const std::string line = nl == std::string::npos
                                 ? res.stdout_text.substr(pos)
                                 : res.stdout_text.substr(pos, nl - pos);
    pos = nl == std::string::npos ? res.stdout_text.size() : nl + 1;
    if (line.empty()) {
      continue;
    }
    glz::generic_u64 doc{};
    REQUIRE(!glz::read_json(doc, line));
    const std::string& type = doc["type"].get_string();
    if (type == "tool_execution_end") {
      const std::string& call_id = doc["toolCallId"].get_string();
      CHECK_FALSE(doc["isError"].get_boolean());
      exec_end_ids.insert(call_id);
      verify_details(call_id, doc["result"]["details"]);
    } else if (type == "message_end" &&
               doc["message"]["role"].get_string() == "toolResult") {
      const std::string& call_id = doc["message"]["toolCallId"].get_string();
      msg_end_ids.insert(call_id);
      verify_details(call_id, doc["message"]["details"]);
    }
  }
  CHECK(exec_end_ids.contains("jm_trunc"));
  CHECK(exec_end_ids.contains("jm_u16"));
  CHECK(exec_end_ids.contains("jm_lossy"));
  CHECK(msg_end_ids.contains("jm_trunc"));
  CHECK(msg_end_ids.contains("jm_u16"));
  CHECK(msg_end_ids.contains("jm_lossy"));
}
