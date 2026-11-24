#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "PikeE2ERunner.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

using pike::test::RunPike;
using pike::test::RunResult;

class TempDir {
 public:
  explicit TempDir(const char* tmpl) {
    std::vector<char> buf(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buf.data()) != nullptr) {
      path_ = buf.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteFile(const std::string& path, std::string_view content) {
  std::filesystem::create_directories(
      std::filesystem::path(path).parent_path());
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  if (!content.empty()) {
    REQUIRE(std::fwrite(content.data(), 1, content.size(), f) ==
            content.size());
  }
  REQUIRE(std::fclose(f) == 0);
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string out;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    out.append(buf, n);
  }
  REQUIRE(std::fclose(f) == 0);
  return out;
}

std::optional<glz::generic> ParseJson(std::string_view text) {
  glz::generic doc{};
  if (glz::read_json(doc, text)) {
    return std::nullopt;
  }
  return doc;
}

std::vector<glz::generic> ParseJsonl(std::string_view text) {
  std::vector<glz::generic> out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    if (!line.empty()) {
      auto parsed = ParseJson(line);
      REQUIRE(parsed.has_value());
      out.push_back(std::move(*parsed));
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return out;
}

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

struct ScriptedCall {
  std::string id;
  std::string name;
  std::string arguments;
};

std::string MakeTurnSse(const std::string& text,
                        const std::vector<ScriptedCall>& calls,
                        const std::string& finish_reason,
                        const std::string& reasoning = {}) {
  std::string sse =
      "data: {\"id\":\"chatcmpl-m6\",\"object\":\"chat.completion.chunk\","
      "\"created\":1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":"
      "0,\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":"
      "null}]}\n\n";
  if (!reasoning.empty()) {
    sse +=
        "data: {\"id\":\"chatcmpl-m6\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"reasoning_content\":\"" +
        JsonEscape(reasoning) + "\"},\"finish_reason\":null}]}\n\n";
  }
  if (!text.empty()) {
    sse +=
        "data: {\"id\":\"chatcmpl-m6\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"content\":\"" +
        JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const auto& c = calls[i];
    sse +=
        "data: {\"id\":\"chatcmpl-m6\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"tool_calls\":[{\"index\":" +
        std::to_string(i) + ",\"id\":\"" + c.id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + c.name +
        "\",\"arguments\":\"" + JsonEscape(c.arguments) +
        "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse +=
      "data: {\"id\":\"chatcmpl-m6\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"" +
      finish_reason +
      "\"}],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":5,"
      "\"total_tokens\":17}}\n\n";
  sse += "data: [DONE]\n\n";
  return sse;
}

// Minimal valid 2x3 PNG header (8-byte sig + IHDR chunk) sufficient for magic
// byte detection and dimension parsing.
std::string MakeMinimalPng2x3() {
  static constexpr std::array<unsigned char, 33> kPng{
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,  // PNG signature
      0x00, 0x00, 0x00, 0x0D,                          // IHDR length = 13
      'I',  'H',  'D',  'R',                           // IHDR
      0x00, 0x00, 0x00, 0x02,                          // width = 2
      0x00, 0x00, 0x00, 0x03,                          // height = 3
      0x08, 0x02, 0x00, 0x00, 0x00,                    // bit depth/color/etc
      0x00, 0x00, 0x00, 0x00,                          // CRC placeholder
  };
  return std::string(reinterpret_cast<const char*>(kPng.data()), kPng.size());
}

std::string MockCatalogJson() {
  return R"([
    {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high","xhigh"],"input_modalities":["text","image"]},
    {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
  ])";
}

// Interactive bidirectional pipe driver for testing `--mode rpc` concurrently.
class RpcPipeClient {
 public:
  RpcPipeClient() = default;
  ~RpcPipeClient() { CloseAndWait(); }
  RpcPipeClient(const RpcPipeClient&) = delete;
  RpcPipeClient& operator=(const RpcPipeClient&) = delete;

  bool Spawn(const std::vector<std::string>& args,
             const std::vector<std::string>& env, const std::string& cwd = {}) {
    int in_p[2]{-1, -1};
    int out_p[2]{-1, -1};
    int err_p[2]{-1, -1};
    if (::pipe(in_p) != 0 || ::pipe(out_p) != 0 || ::pipe(err_p) != 0) {
      return false;
    }
    const pid_t child = ::fork();
    if (child < 0) {
      return false;
    }
    if (child == 0) {
      if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
        ::_exit(127);
      }
      ::dup2(in_p[0], STDIN_FILENO);
      ::dup2(out_p[1], STDOUT_FILENO);
      ::dup2(err_p[1], STDERR_FILENO);
      for (int fd :
           {in_p[0], in_p[1], out_p[0], out_p[1], err_p[0], err_p[1]}) {
        ::close(fd);
      }
      std::vector<std::string> argv_storage;
      argv_storage.push_back(PIKE_E2E_PIKE_BIN);
      argv_storage.insert(argv_storage.end(), args.begin(), args.end());
      std::vector<char*> argv;
      for (auto& s : argv_storage) {
        argv.push_back(s.data());
      }
      argv.push_back(nullptr);

      std::vector<std::string> env_storage = env;
      std::vector<char*> envp;
      for (auto& s : env_storage) {
        envp.push_back(s.data());
      }
      envp.push_back(nullptr);

      ::execve(PIKE_E2E_PIKE_BIN, argv.data(), envp.data());
      _exit(127);
    }

    ::close(in_p[0]);
    ::close(out_p[1]);
    ::close(err_p[1]);
    pid_ = child;
    stdin_fd_ = in_p[1];
    stdout_fd_ = out_p[0];
    stderr_fd_ = err_p[0];
    return true;
  }

  void SendLine(std::string_view json_line) {
    std::string framed{json_line};
    framed.push_back('\n');
    std::size_t off = 0;
    while (off < framed.size()) {
      const ssize_t n =
          ::write(stdin_fd_, framed.data() + off, framed.size() - off);
      REQUIRE(n > 0);
      off += static_cast<std::size_t>(n);
    }
  }

  std::optional<glz::generic> ReadNextJson(int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (true) {
      if (const std::size_t nl = buf_.find('\n'); nl != std::string::npos) {
        std::string line = buf_.substr(0, nl);
        buf_.erase(0, nl + 1);
        if (!line.empty()) {
          return ParseJson(line);
        }
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return std::nullopt;
      }
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      pollfd pfd{.fd = stdout_fd_, .events = POLLIN, .revents = 0};
      const int rc = ::poll(&pfd, 1, std::max(1, rem));
      if (rc <= 0) {
        continue;
      }
      char chunk[4096];
      const ssize_t n = ::read(stdout_fd_, chunk, sizeof(chunk));
      if (n > 0) {
        buf_.append(chunk, static_cast<std::size_t>(n));
      } else if (n == 0) {
        return std::nullopt;
      }
    }
  }

  // Reads JSON lines until a response with matching `id` arrives, recording
  // any interleaved events into `events_out`.
  std::optional<glz::generic> WaitResponse(
      std::string_view expected_id,
      std::vector<glz::generic>* events_out = nullptr, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now())
              .count());
      auto msg = ReadNextJson(std::max(1, rem));
      if (!msg.has_value()) {
        return std::nullopt;
      }
      if (msg->is_object()) {
        const auto& obj = msg->get_object();
        const auto type_it = obj.find("type");
        const auto id_it = obj.find("id");
        if (type_it != obj.end() && type_it->second.is_string() &&
            type_it->second.get<std::string>() == "response" &&
            id_it != obj.end() && id_it->second.is_string() &&
            id_it->second.get<std::string>() == expected_id) {
          return msg;
        }
      }
      if (events_out != nullptr) {
        events_out->push_back(std::move(*msg));
      }
    }
    return std::nullopt;
  }

  std::optional<glz::generic> WaitEventType(
      std::string_view expected_type,
      std::vector<glz::generic>* collected = nullptr, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
      const int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now())
              .count());
      auto msg = ReadNextJson(std::max(1, rem));
      if (!msg.has_value()) {
        return std::nullopt;
      }
      const bool match =
          msg->is_object() && msg->get_object().contains("type") &&
          msg->get_object().at("type").is_string() &&
          msg->get_object().at("type").get<std::string>() == expected_type;
      if (collected != nullptr) {
        collected->push_back(*msg);
      }
      if (match) {
        return msg;
      }
    }
    return std::nullopt;
  }

  int CloseAndWait() {
    if (stdin_fd_ >= 0) {
      ::close(stdin_fd_);
      stdin_fd_ = -1;
    }
    if (stdout_fd_ >= 0) {
      ::close(stdout_fd_);
      stdout_fd_ = -1;
    }
    if (stderr_fd_ >= 0) {
      ::close(stderr_fd_);
      stderr_fd_ = -1;
    }
    int code = -1;
    if (pid_ > 0) {
      int status = 0;
      if (::waitpid(pid_, &status, 0) == pid_ && WIFEXITED(status)) {
        code = WEXITSTATUS(status);
      }
      pid_ = -1;
    }
    return code;
  }

 private:
  pid_t pid_{-1};
  int stdin_fd_{-1};
  int stdout_fd_{-1};
  int stderr_fd_{-1};
  std::string buf_{};
};

}  // namespace

TEST_CASE(
    "CLI parity E2E: --list-models, --model, --models, --thinking, --export, "
    "--offline, --verbose, @image, and process markers") {
  TempDir work{"/tmp/pike-cli-parity-XXXXXX"};
  TempDir capture{"/tmp/pike-cli-capture-XXXXXX"};
  TempDir sessions{"/tmp/pike-cli-sessions-XXXXXX"};
  REQUIRE(!work.Path().empty());

  const std::vector<std::string> catalog_env{
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_MODELS=" + MockCatalogJson(),
      "PIKE_SESSION_DIR=" + sessions.Path(),
      "PIKE_MOCK_CAPTURE_DIR=" + capture.Path(),
  };

  SUBCASE("--list-models lists table columns and supports fuzzy search") {
    const RunResult all = RunPike({"--list-models"}, catalog_env);
    CHECK(all.exit_code == 0);
    CHECK(all.stdout_text.find("provider") != std::string::npos);
    CHECK(all.stdout_text.find("max-out") != std::string::npos);
    CHECK(all.stdout_text.find("thinking") != std::string::npos);
    CHECK(all.stdout_text.find("images") != std::string::npos);
    CHECK(all.stdout_text.find("claude-sonnet-4-5") != std::string::npos);
    CHECK(all.stdout_text.find("gpt-4o-mini") != std::string::npos);
    CHECK(all.stdout_text.find("200K") != std::string::npos);

    const RunResult filtered =
        RunPike({"--list-models", "sonnet"}, catalog_env);
    CHECK(filtered.exit_code == 0);
    CHECK(filtered.stdout_text.find("claude-sonnet-4-5") != std::string::npos);
    CHECK(filtered.stdout_text.find("gpt-4o-mini") == std::string::npos);

    const RunResult none =
        RunPike({"--list-models", "nonexistent"}, catalog_env);
    CHECK(none.exit_code == 0);
    CHECK(none.stdout_text.find("No models matching \"nonexistent\"") !=
          std::string::npos);
  }

  SUBCASE(
      "--model pattern:thinking, --thinking precedence, --offline, --verbose") {
    const RunResult r1 = RunPike(
        {"--model", "sonnet:high", "--offline", "--verbose", "-p", "hello"},
        catalog_env, work.Path());
    CHECK(r1.exit_code == 0);
    const auto req0 = ParseJson(ReadFile(capture.Path() + "/request-0.json"));
    REQUIRE(req0.has_value());
    CHECK((*req0)["model"].get_string() == "claude-sonnet-4-5");
    CHECK((*req0)["thinking"].get_string() == "high");

    TempDir cap2{"/tmp/pike-cli-capture2-XXXXXX"};
    std::vector<std::string> env2 = catalog_env;
    env2.back() = "PIKE_MOCK_CAPTURE_DIR=" + cap2.Path();
    const RunResult r2 =
        RunPike({"--model", "sonnet:low", "--thinking", "xhigh", "-p", "hello"},
                env2, work.Path());
    CHECK(r2.exit_code == 0);
    const auto req1 = ParseJson(ReadFile(cap2.Path() + "/request-0.json"));
    REQUIRE(req1.has_value());
    CHECK((*req1)["model"].get_string() == "claude-sonnet-4-5");
    CHECK((*req1)["thinking"].get_string() == "xhigh");
  }

  SUBCASE("@path attaches both text (BOM stripped) and PNG image blocks") {
    WriteFile(work.Path() + "/notes.txt", "\xEF\xBB\xBFhello bom\n");
    WriteFile(work.Path() + "/pic.png", MakeMinimalPng2x3());

    const RunResult res =
        RunPike({"-p", "--", "@notes.txt", "@pic.png", "-describe this"},
                catalog_env, work.Path());
    CHECK(res.exit_code == 0);
    const auto req = ParseJson(ReadFile(capture.Path() + "/request-0.json"));
    REQUIRE(req.has_value());
    const auto& msg = (*req)["messages"].get_array()[0];
    const std::string content = msg["content"].get_string();
    CHECK(content.find("hello bom") != std::string::npos);
    CHECK(content.find("[Image dimensions: 2x3]") != std::string::npos);
    CHECK(content.find("-describe this") != std::string::npos);

    const auto& blocks = msg["content_blocks"].get_array();
    REQUIRE(blocks.size() == 2);
    CHECK(blocks[0]["type"].get_string() == "text");
    CHECK(blocks[1]["type"].get_string() == "image");
    CHECK(blocks[1]["mime_type"].get_string() == "image/png");
    CHECK(!blocks[1]["data"].get_string().empty());
  }

  SUBCASE("--export exports a JSONL session file to HTML") {
    const RunResult run =
        RunPike({"-p", "export me"}, catalog_env, work.Path());
    REQUIRE(run.exit_code == 0);
    const auto listed =
        pike::session::ListPersistedSessions(sessions.Path(), work.Path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);

    const std::string out_html = work.Path() + "/exported.html";
    const RunResult exp =
        RunPike({"--export", (*listed)[0].path, out_html}, catalog_env);
    CHECK(exp.exit_code == 0);
    CHECK(exp.stdout_text == "Exported to: " + out_html + "\n");
    const std::string html = ReadFile(out_html);
    CHECK(html.find("<!DOCTYPE html>") != std::string::npos);
    CHECK(html.find("export me") != std::string::npos);
  }

  SUBCASE("legacy pike models and pike sessions subcommands are removed") {
    const RunResult help = RunPike({"--help"}, {"PIKE_PROVIDER=mock"});
    CHECK(help.exit_code == 0);
    CHECK(help.stdout_text.find("--list-models") != std::string::npos);
    CHECK(help.stdout_text.find("--mode") != std::string::npos);
    CHECK(help.stdout_text.find("List magpie chat models") ==
          std::string::npos);
    CHECK(help.stdout_text.find("List persisted sessions") ==
          std::string::npos);
  }

  SUBCASE("AI_AGENT=pike and PIKE_CODING_AGENT=true are exported to tools") {
    TempDir script_dir{"/tmp/pike-cli-env-script-XXXXXX"};
    WriteFile(
        script_dir.Path() + "/turn-0.sse",
        MakeTurnSse(
            "",
            {ScriptedCall{
                .id = "c_env",
                .name = "bash",
                .arguments =
                    R"({"command":"printf '%s|%s' \"$AI_AGENT\" \"$PIKE_CODING_AGENT\""})"}},
            "tool_calls"));
    WriteFile(script_dir.Path() + "/turn-1.sse",
              MakeTurnSse("checked env", {}, "stop"));

    const RunResult res =
        RunPike({"-p", "check markers"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + capture.Path()},
                work.Path());
    CHECK(res.exit_code == 0);
    const auto req1 = ParseJson(ReadFile(capture.Path() + "/request-1.json"));
    REQUIRE(req1.has_value());
    const auto& msgs = (*req1)["messages"].get_array();
    REQUIRE(msgs.size() >= 3);
    CHECK(msgs[2]["content"].get_string().find("pike|true") !=
          std::string::npos);
  }
}

TEST_CASE(
    "JSON mode E2E: --mode json emits session header and pi-canonical JSONL "
    "events with ADR-0007 exit codes") {
  TempDir work{"/tmp/pike-json-work-XXXXXX"};
  TempDir script_dir{"/tmp/pike-json-script-XXXXXX"};
  REQUIRE(!work.Path().empty());

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("Let me run that.",
                  {ScriptedCall{.id = "call_echo",
                                .name = "bash",
                                .arguments = R"({"command":"echo json-ok"})"}},
                  "tool_calls", "Thinking about echo."));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("All done.", {}, "stop"));

  const RunResult ok =
      RunPike({"--mode", "json", "run echo"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path()},
              work.Path());
  CHECK(ok.exit_code == 0);
  CHECK(ok.stderr_text.empty());

  const auto events = ParseJsonl(ok.stdout_text);
  REQUIRE(events.size() >= 10);

  // First line MUST be the v3 session header.
  CHECK(events[0]["type"].get_string() == "session");
  CHECK(events[0]["version"].get<double>() == 3.0);
  CHECK(!events[0]["id"].get_string().empty());
  CHECK(!events[0]["timestamp"].get_string().empty());

  bool saw_agent_start = false;
  bool saw_thinking_delta = false;
  bool saw_text_delta = false;
  bool saw_tool_start = false;
  bool saw_tool_end = false;
  bool saw_turn_end = false;
  bool saw_agent_end = false;
  bool saw_settled = false;
  for (const auto& ev : events) {
    const std::string t = ev["type"].get_string();
    if (t == "agent_start") saw_agent_start = true;
    if (t == "message_update") {
      // Delta-only wire projection (#7911): carries usage, never
      // message/partial.
      CHECK(ev.get_object().contains("usage"));
      CHECK(!ev.get_object().contains("message"));
      const auto& ame = ev["assistantMessageEvent"];
      CHECK(!ame.get_object().contains("partial"));
      const std::string at = ame["type"].get_string();
      if (at == "thinking_delta") saw_thinking_delta = true;
      if (at == "text_delta") saw_text_delta = true;
    }
    if (t == "tool_execution_start") {
      saw_tool_start = true;
      CHECK(ev["toolCallId"].get_string() == "call_echo");
      CHECK(ev["toolName"].get_string() == "bash");
    }
    if (t == "tool_execution_end") {
      saw_tool_end = true;
      CHECK(ev["toolCallId"].get_string() == "call_echo");
      CHECK(ev["isError"].get<bool>() == false);
    }
    if (t == "turn_end") saw_turn_end = true;
    if (t == "agent_end") {
      saw_agent_end = true;
      CHECK(!ev["messages"].get_array().empty());
    }
    if (t == "agent_settled") {
      saw_settled = true;
      CHECK(ev["aborted"].get<bool>() == false);
    }
  }
  CHECK(saw_agent_start);
  CHECK(saw_thinking_delta);
  CHECK(saw_text_delta);
  CHECK(saw_tool_start);
  CHECK(saw_tool_end);
  CHECK(saw_turn_end);
  CHECK(saw_agent_end);
  CHECK(saw_settled);

  SUBCASE("aborted run exits non-zero and emits agent_settled aborted=true") {
    const RunResult aborted = RunPike(
        {"--mode", "json", "abort me"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=Cancelled:operator aborted",
         "PIKE_RECOVERY_MAX_RETRIES=0"},
        work.Path());
    CHECK(aborted.exit_code == 1);
    const auto evs = ParseJsonl(aborted.stdout_text);
    REQUIRE(evs.size() >= 3);
    CHECK(evs.front()["type"].get_string() == "session");
    CHECK(evs.back()["type"].get_string() == "agent_settled");
    CHECK(evs.back()["aborted"].get<bool>() == true);
  }

  SUBCASE("error run exits non-zero") {
    const RunResult failed =
        RunPike({"--mode", "json", "fail me"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:too many",
                 "PIKE_RECOVERY_MAX_RETRIES=0"},
                work.Path());
    CHECK(failed.exit_code == 1);
    const auto evs = ParseJsonl(failed.stdout_text);
    REQUIRE(evs.size() >= 3);
    CHECK(evs.back()["type"].get_string() == "agent_settled");
    CHECK(evs.back()["aborted"].get<bool>() == false);
  }
}

TEST_CASE(
    "RPC mode E2E: concurrent live commands during active tool execution and "
    "abort / abort_bash on single EventLoop") {
  TempDir work{"/tmp/pike-rpc-concurrent-XXXXXX"};
  TempDir script_dir{"/tmp/pike-rpc-script-XXXXXX"};
  TempDir sessions{"/tmp/pike-rpc-sessions-XXXXXX"};
  REQUIRE(!work.Path().empty());

  // Turn 0 starts a long-running bash tool so stdin stays live while the
  // Prompt Run is actively executing on the reactor.
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse(
          "",
          {ScriptedCall{.id = "call_sleep",
                        .name = "bash",
                        .arguments = R"({"command":"echo ready; sleep 10"})"}},
          "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("after sleep", {}, "stop"));

  RpcPipeClient rpc;
  REQUIRE(
      rpc.Spawn({"--mode", "rpc"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + script_dir.Path(),
                 "PIKE_SESSION_DIR=" + sessions.Path()},
                work.Path()));

  // Send prompt: must receive immediate ack before the 10s tool finishes.
  rpc.SendLine(R"({"id":"p1","type":"prompt","message":"run slow tool"})");
  auto p1_resp = rpc.WaitResponse("p1");
  REQUIRE(p1_resp.has_value());
  CHECK((*p1_resp)["success"].get<bool>() == true);
  CHECK((*p1_resp)["data"]["disposition"].get_string() == "started");

  // Wait until tool_execution_start confirms the tool is actively running.
  auto tool_start = rpc.WaitEventType("tool_execution_start");
  REQUIRE(tool_start.has_value());
  CHECK((*tool_start)["toolCallId"].get_string() == "call_sleep");

  // While the run is active: get_state reports isStreaming=true immediately.
  rpc.SendLine(R"({"id":"s1","type":"get_state"})");
  auto s1_resp = rpc.WaitResponse("s1");
  REQUIRE(s1_resp.has_value());
  CHECK((*s1_resp)["success"].get<bool>() == true);
  CHECK((*s1_resp)["data"]["isStreaming"].get<bool>() == true);

  // prompt without streamingBehavior while streaming returns an error.
  rpc.SendLine(R"({"id":"p_err","type":"prompt","message":"oops"})");
  auto p_err_resp = rpc.WaitResponse("p_err");
  REQUIRE(p_err_resp.has_value());
  CHECK((*p_err_resp)["success"].get<bool>() == false);
  CHECK((*p_err_resp)["error"].get_string().find("streamingBehavior") !=
        std::string::npos);

  // steer + follow_up + clear_queue work concurrently while streaming.
  rpc.SendLine(R"({"id":"st1","type":"steer","message":"steer msg"})");
  auto st1_resp = rpc.WaitResponse("st1");
  REQUIRE(st1_resp.has_value());
  CHECK((*st1_resp)["success"].get<bool>() == true);
  CHECK((*st1_resp)["data"]["disposition"].get_string() == "queued");

  rpc.SendLine(R"({"id":"fu1","type":"follow_up","message":"followup msg"})");
  auto fu1_resp = rpc.WaitResponse("fu1");
  REQUIRE(fu1_resp.has_value());
  CHECK((*fu1_resp)["success"].get<bool>() == true);

  rpc.SendLine(R"({"id":"cq1","type":"clear_queue"})");
  auto cq1_resp = rpc.WaitResponse("cq1");
  REQUIRE(cq1_resp.has_value());
  CHECK((*cq1_resp)["success"].get<bool>() == true);
  REQUIRE((*cq1_resp)["data"]["steering"].get_array().size() == 1);
  CHECK((*cq1_resp)["data"]["steering"].get_array()[0].get_string() ==
        "steer msg");
  REQUIRE((*cq1_resp)["data"]["followUp"].get_array().size() == 1);
  CHECK((*cq1_resp)["data"]["followUp"].get_array()[0].get_string() ==
        "followup msg");

  // abort cancels the active 10s tool immediately and settles aborted=true.
  rpc.SendLine(R"({"id":"ab1","type":"abort"})");
  std::vector<glz::generic> abort_events;
  auto ab1_resp = rpc.WaitResponse("ab1", &abort_events);
  REQUIRE(ab1_resp.has_value());
  CHECK((*ab1_resp)["success"].get<bool>() == true);

  bool already_settled = false;
  for (const auto& ev : abort_events) {
    if (ev.is_object() && ev.get_object().contains("type") &&
        ev["type"].get_string() == "agent_settled" &&
        ev["aborted"].get<bool>() == true) {
      already_settled = true;
    }
  }
  if (!already_settled) {
    auto settled = rpc.WaitEventType("agent_settled");
    REQUIRE(settled.has_value());
    CHECK((*settled)["aborted"].get<bool>() == true);
  }

  // Concurrent user bash + abort_bash:
  rpc.SendLine(
      R"({"id":"b_ok","type":"bash","command":"printf '%s|%s' \"$AI_AGENT\" \"$PIKE_CODING_AGENT\""})");
  auto b_ok = rpc.WaitResponse("b_ok");
  REQUIRE(b_ok.has_value());
  CHECK((*b_ok)["success"].get<bool>() == true);
  CHECK((*b_ok)["data"]["output"].get_string() == "pike|true");
  CHECK((*b_ok)["data"]["exitCode"].get<double>() == 0.0);
  CHECK((*b_ok)["data"]["cancelled"].get<bool>() == false);

  rpc.SendLine(
      R"({"id":"b_slow","type":"bash","command":"sleep 10","excludeFromContext":true})");
  // get_state responds live while bash is running!
  rpc.SendLine(R"({"id":"s_mid","type":"get_state"})");
  auto s_mid = rpc.WaitResponse("s_mid");
  REQUIRE(s_mid.has_value());
  CHECK((*s_mid)["success"].get<bool>() == true);

  rpc.SendLine(R"({"id":"ab_bash","type":"abort_bash"})");
  bool saw_b_slow_cancelled = false;
  bool saw_ab_bash_ok = false;
  for (int i = 0; i < 20 && (!saw_b_slow_cancelled || !saw_ab_bash_ok); ++i) {
    auto msg = rpc.ReadNextJson(3000);
    REQUIRE(msg.has_value());
    if (msg->is_object() && msg->get_object().contains("id") &&
        (*msg)["id"].is_string()) {
      const std::string rid = (*msg)["id"].get_string();
      if (rid == "ab_bash") {
        CHECK((*msg)["success"].get<bool>() == true);
        saw_ab_bash_ok = true;
      } else if (rid == "b_slow") {
        CHECK((*msg)["success"].get<bool>() == true);
        CHECK((*msg)["data"]["cancelled"].get<bool>() == true);
        saw_b_slow_cancelled = true;
      }
    }
  }
  CHECK(saw_ab_bash_ok);
  CHECK(saw_b_slow_cancelled);

  CHECK(rpc.CloseAndWait() == 0);
}

TEST_CASE(
    "RPC mode E2E: full command contract (images, state, models, thinking, "
    "queue modes, compaction, session lifecycle, errors)") {
  TempDir work{"/tmp/pike-rpc-full-XXXXXX"};
  TempDir agent_dir{"/tmp/pike-rpc-agent-XXXXXX"};
  TempDir sessions{"/tmp/pike-rpc-full-sessions-XXXXXX"};
  TempDir capture{"/tmp/pike-rpc-full-capture-XXXXXX"};
  REQUIRE(!work.Path().empty());

  // Seed one skill and one prompt template so `get_commands` returns both.
  WriteFile(agent_dir.Path() + "/skills/demo/SKILL.md",
            "---\nname: demo\ndescription: Demo skill\n---\nSkill body\n");
  WriteFile(agent_dir.Path() + "/prompts/greet.md",
            "---\ndescription: Greet prompt\n---\nHello $1\n");

  // Reject @file arguments in RPC mode.
  const RunResult reject_file =
      RunPike({"--mode", "rpc", "@notes.txt"}, {"PIKE_PROVIDER=mock"});
  CHECK(reject_file.exit_code == 2);
  CHECK(reject_file.stderr_text.find("not supported in RPC mode") !=
        std::string::npos);

  RpcPipeClient rpc;
  REQUIRE(
      rpc.Spawn({"--mode", "rpc", "--models", "anthropic/*,openai/*"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_MODELS=" + MockCatalogJson(),
                 "PIKE_CONFIG_DIR=" + agent_dir.Path(),
                 "PIKE_SESSION_DIR=" + sessions.Path(),
                 "PIKE_MOCK_CAPTURE_DIR=" + capture.Path()},
                work.Path()));

  // Invalid JSON and unknown command with id preservation.
  rpc.SendLine("{not valid json");
  auto parse_err = rpc.ReadNextJson();
  REQUIRE(parse_err.has_value());
  CHECK((*parse_err)["type"].get_string() == "response");
  CHECK((*parse_err)["command"].get_string() == "parse");
  CHECK((*parse_err)["success"].get<bool>() == false);

  rpc.SendLine(R"({"id":"unk1","type":"no_such_cmd"})");
  auto unk_resp = rpc.WaitResponse("unk1");
  REQUIRE(unk_resp.has_value());
  CHECK((*unk_resp)["success"].get<bool>() == false);
  CHECK((*unk_resp)["command"].get_string() == "no_such_cmd");
  CHECK((*unk_resp)["error"].get_string() == "Unknown command: no_such_cmd");

  // Model & thinking commands.
  rpc.SendLine(R"({"id":"m_avail","type":"get_available_models"})");
  auto m_avail = rpc.WaitResponse("m_avail");
  REQUIRE(m_avail.has_value());
  CHECK((*m_avail)["data"]["models"].get_array().size() == 2);

  rpc.SendLine(
      R"({"id":"t_set","type":"set_thinking_level","level":"medium"})");
  auto t_set = rpc.WaitResponse("t_set");
  REQUIRE(t_set.has_value());
  CHECK((*t_set)["success"].get<bool>() == true);

  rpc.SendLine(R"({"id":"t_cyc","type":"cycle_thinking_level"})");
  auto t_cyc = rpc.WaitResponse("t_cyc");
  REQUIRE(t_cyc.has_value());
  CHECK((*t_cyc)["data"]["level"].get_string() == "high");

  // Cycle to non-reasoning gpt-4o-mini -> cycle_thinking_level returns null.
  rpc.SendLine(R"({"id":"m_cyc","type":"cycle_model"})");
  auto m_cyc = rpc.WaitResponse("m_cyc");
  REQUIRE(m_cyc.has_value());
  CHECK((*m_cyc)["data"]["model"]["id"].get_string() == "gpt-4o-mini");
  CHECK((*m_cyc)["data"]["isScoped"].get<bool>() == true);

  rpc.SendLine(R"({"id":"t_null","type":"cycle_thinking_level"})");
  auto t_null = rpc.WaitResponse("t_null");
  REQUIRE(t_null.has_value());
  CHECK((*t_null)["data"].is_null());

  rpc.SendLine(
      R"({"id":"m_set","type":"set_model","provider":"anthropic","modelId":"claude-sonnet-4-5"})");
  auto m_set = rpc.WaitResponse("m_set");
  REQUIRE(m_set.has_value());
  CHECK((*m_set)["data"]["id"].get_string() == "claude-sonnet-4-5");

  // Queue modes & auto compaction.
  rpc.SendLine(R"({"id":"sm","type":"set_steering_mode","mode":"all"})");
  REQUIRE((*rpc.WaitResponse("sm"))["success"].get<bool>() == true);
  rpc.SendLine(R"({"id":"fm","type":"set_follow_up_mode","mode":"all"})");
  REQUIRE((*rpc.WaitResponse("fm"))["success"].get<bool>() == true);
  rpc.SendLine(R"({"id":"ac","type":"set_auto_compaction","enabled":false})");
  REQUIRE((*rpc.WaitResponse("ac"))["success"].get<bool>() == true);

  // Prompt with inline image attachment.
  rpc.SendLine(
      R"({"id":"p_img","type":"prompt","message":"inspect image","images":[{"type":"image","data":"AAAA","mimeType":"image/png"}]})");
  auto p_img = rpc.WaitResponse("p_img");
  REQUIRE(p_img.has_value());
  CHECK((*p_img)["success"].get<bool>() == true);
  REQUIRE(rpc.WaitEventType("agent_settled").has_value());

  const auto cap0 = ParseJson(ReadFile(capture.Path() + "/request-0.json"));
  REQUIRE(cap0.has_value());
  const auto& cap_blocks =
      (*cap0)["messages"].get_array()[0]["content_blocks"].get_array();
  REQUIRE(cap_blocks.size() == 2);
  CHECK(cap_blocks[1]["type"].get_string() == "image");
  CHECK(cap_blocks[1]["mime_type"].get_string() == "image/png");

  // Inspection commands: get_state, get_messages, get_last_assistant_text,
  // get_session_stats, get_commands, get_fork_messages.
  rpc.SendLine(R"({"id":"st","type":"get_state"})");
  auto st = rpc.WaitResponse("st");
  REQUIRE(st.has_value());
  CHECK((*st)["data"]["steeringMode"].get_string() == "all");
  CHECK((*st)["data"]["followUpMode"].get_string() == "all");
  CHECK((*st)["data"]["autoCompactionEnabled"].get<bool>() == false);
  CHECK((*st)["data"]["messageCount"].get<double>() == 2.0);
  const std::string first_session_file =
      (*st)["data"]["sessionFile"].get_string();
  REQUIRE(!first_session_file.empty());

  rpc.SendLine(R"({"id":"msgs","type":"get_messages"})");
  auto msgs = rpc.WaitResponse("msgs");
  REQUIRE(msgs.has_value());
  CHECK((*msgs)["data"]["messages"].get_array().size() == 2);

  rpc.SendLine(R"({"id":"last","type":"get_last_assistant_text"})");
  auto last = rpc.WaitResponse("last");
  REQUIRE(last.has_value());
  CHECK((*last)["data"]["text"].get_string() ==
        "Hello from the pike mock adapter.");

  rpc.SendLine(R"({"id":"stats","type":"get_session_stats"})");
  auto stats = rpc.WaitResponse("stats");
  REQUIRE(stats.has_value());
  CHECK((*stats)["data"]["userMessages"].get<double>() == 1.0);
  CHECK((*stats)["data"]["assistantMessages"].get<double>() == 1.0);

  rpc.SendLine(R"({"id":"cmds","type":"get_commands"})");
  auto cmds = rpc.WaitResponse("cmds");
  REQUIRE(cmds.has_value());
  bool saw_prompt_cmd = false;
  bool saw_skill_cmd = false;
  for (const auto& c : (*cmds)["data"]["commands"].get_array()) {
    if (c["name"].get_string() == "greet" &&
        c["source"].get_string() == "prompt") {
      saw_prompt_cmd = true;
    }
    if (c["name"].get_string() == "skill:demo" &&
        c["source"].get_string() == "skill") {
      saw_skill_cmd = true;
    }
  }
  CHECK(saw_prompt_cmd);
  CHECK(saw_skill_cmd);

  rpc.SendLine(R"({"id":"fmsgs","type":"get_fork_messages"})");
  auto fmsgs = rpc.WaitResponse("fmsgs");
  REQUIRE(fmsgs.has_value());
  REQUIRE((*fmsgs)["data"]["messages"].get_array().size() == 1);
  const std::string user_entry_id =
      (*fmsgs)["data"]["messages"].get_array()[0]["entryId"].get_string();
  CHECK((*fmsgs)["data"]["messages"].get_array()[0]["text"].get_string() ==
        "inspect image");

  // compact on tiny history cleanly reports nothing-to-compact error.
  rpc.SendLine(R"({"id":"cmp","type":"compact"})");
  auto cmp = rpc.WaitResponse("cmp");
  REQUIRE(cmp.has_value());
  CHECK((*cmp)["success"].get<bool>() == false);
  CHECK((*cmp)["error"].get_string().find("nothing to compact") !=
        std::string::npos);

  // Session lifecycle: set_session_name, export_html, fork, new_session,
  // switch_session.
  rpc.SendLine(R"({"id":"sn_bad","type":"set_session_name","name":"   "})");
  CHECK((*rpc.WaitResponse("sn_bad"))["success"].get<bool>() == false);

  rpc.SendLine(
      R"({"id":"sn_ok","type":"set_session_name","name":"RPC Session"})");
  CHECK((*rpc.WaitResponse("sn_ok"))["success"].get<bool>() == true);

  const std::string html_out = work.Path() + "/rpc-export.html";
  rpc.SendLine(R"({"id":"exp","type":"export_html","outputPath":")" +
               JsonEscape(html_out) + R"("})");
  auto exp = rpc.WaitResponse("exp");
  REQUIRE(exp.has_value());
  CHECK((*exp)["success"].get<bool>() == true);
  CHECK((*exp)["data"]["path"].get_string() == html_out);
  CHECK(std::filesystem::exists(html_out));

  rpc.SendLine(R"({"id":"fk","type":"fork","entryId":")" + user_entry_id +
               R"("})");
  auto fk = rpc.WaitResponse("fk");
  REQUIRE(fk.has_value());
  CHECK((*fk)["success"].get<bool>() == true);
  CHECK((*fk)["data"]["text"].get_string() == "inspect image");
  CHECK((*fk)["data"]["cancelled"].get<bool>() == false);

  rpc.SendLine(R"({"id":"ns","type":"new_session"})");
  auto ns = rpc.WaitResponse("ns");
  REQUIRE(ns.has_value());
  CHECK((*ns)["success"].get<bool>() == true);
  CHECK((*ns)["data"]["cancelled"].get<bool>() == false);

  rpc.SendLine(R"({"id":"sw","type":"switch_session","sessionPath":")" +
               JsonEscape(first_session_file) + R"("})");
  auto sw = rpc.WaitResponse("sw");
  REQUIRE(sw.has_value());
  CHECK((*sw)["success"].get<bool>() == true);
  CHECK((*sw)["data"]["cancelled"].get<bool>() == false);

  rpc.SendLine(R"({"id":"st_after","type":"get_state"})");
  auto st_after = rpc.WaitResponse("st_after");
  REQUIRE(st_after.has_value());
  CHECK((*st_after)["data"]["sessionName"].get_string() == "RPC Session");
  CHECK((*st_after)["data"]["messageCount"].get<double>() == 2.0);

  CHECK(rpc.CloseAndWait() == 0);
}

TEST_CASE(
    "RPC E2E: slow MCP server does not block stdin command admission or clean "
    "shutdown") {
  TempDir work{"/tmp/pike-rpc-async-mcp-XXXXXX"};
  REQUIRE(!work.Path().empty());

  const std::string mcp_path = work.Path() + "/mcp.json";
  const std::string mcp_json =
      std::string{R"({"mcpServers":{"slow":{"command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["slow-init"],"exposure":"direct"}}})";
  WriteFile(mcp_path, mcp_json);

  const std::vector<std::string> env{
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=" + work.Path(),
      "PIKE_PROVIDER=mock",
      "PIKE_WORKSPACE=" + work.Path(),
      "PIKE_CONFIG_DIR=" + work.Path() + "/agent",
      "PIKE_MCP_CONFIG=" + mcp_path,
  };

  RpcPipeClient rpc;
  REQUIRE(rpc.Spawn({"--mode", "rpc", "--no-session"}, env, work.Path()));

  rpc.SendLine(R"({"id":"st_fast","type":"get_state"})");
  auto resp = rpc.WaitResponse("st_fast", nullptr, /*timeout_ms=*/2000);
  REQUIRE(resp.has_value());
  CHECK((*resp)["success"].get<bool>() == true);
  CHECK((*resp)["data"]["isStreaming"].get<bool>() == false);

  CHECK(rpc.CloseAndWait() == 0);
}

TEST_CASE(
    "RPC E2E: thinkingLevel, get_entries, get_tree, bash_execution_update, "
    "and compact metadata") {
  TempDir work{"/tmp/pike-rpc-slice15-XXXXXX"};
  TempDir agent_dir{"/tmp/pike-rpc-slice15-agent-XXXXXX"};
  TempDir sessions{"/tmp/pike-rpc-slice15-sessions-XXXXXX"};
  REQUIRE(!work.Path().empty());

  WriteFile(agent_dir.Path() + "/config.json",
            R"({"compaction":{"keep_recent_tokens":0}})");

  RpcPipeClient rpc;
  REQUIRE(
      rpc.Spawn({"--mode", "rpc", "--thinking", "high"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_MODELS=" + MockCatalogJson(),
                 "PIKE_CONFIG_DIR=" + agent_dir.Path(),
                 "PIKE_SESSION_DIR=" + sessions.Path()},
                work.Path()));

  // 1. Run two turns so manual compaction can summarize the older turn while
  // checking live `message_start` / `message_end` `thinkingLevel`.
  rpc.SendLine(R"({"id":"p1","type":"prompt","message":"first turn prompt"})");
  REQUIRE((*rpc.WaitResponse("p1"))["success"].get<bool>() == true);
  bool saw_msg_start_thk = false;
  bool saw_msg_end_thk = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (std::chrono::steady_clock::now() < deadline) {
    auto ev = rpc.ReadNextJson(2000);
    REQUIRE(ev.has_value());
    if ((*ev)["type"].get<std::string>() == "message_start" &&
        (*ev)["message"]["role"].get<std::string>() == "assistant" &&
        (*ev)["message"].get_object().contains("thinkingLevel") &&
        (*ev)["message"]["thinkingLevel"].get<std::string>() == "high") {
      saw_msg_start_thk = true;
    }
    if ((*ev)["type"].get<std::string>() == "message_end" &&
        (*ev)["message"]["role"].get<std::string>() == "assistant" &&
        (*ev)["message"].get_object().contains("thinkingLevel") &&
        (*ev)["message"]["thinkingLevel"].get<std::string>() == "high") {
      saw_msg_end_thk = true;
    }
    if ((*ev)["type"].get<std::string>() == "agent_settled") {
      break;
    }
  }
  CHECK(saw_msg_start_thk);
  CHECK(saw_msg_end_thk);

  rpc.SendLine(R"({"id":"p2","type":"prompt","message":"second turn prompt"})");
  REQUIRE((*rpc.WaitResponse("p2"))["success"].get<bool>() == true);
  REQUIRE(rpc.WaitEventType("agent_settled").has_value());

  // 2. get_entries (full, since cursor, and missing cursor) + get_tree.
  rpc.SendLine(R"({"id":"ge_all","type":"get_entries"})");
  auto ge_all = rpc.WaitResponse("ge_all");
  REQUIRE(ge_all.has_value());
  CHECK((*ge_all)["success"].get<bool>() == true);
  const auto& all_entries =
      (*ge_all)["data"]["entries"].get<glz::generic::array_t>();
  REQUIRE(all_entries.size() >= 4);
  const std::string first_id = all_entries[0]["id"].get<std::string>();
  const std::string leaf_id = (*ge_all)["data"]["leafId"].get<std::string>();
  CHECK(!leaf_id.empty());

  rpc.SendLine(R"({"id":"ge_since","type":"get_entries","since":")" + first_id +
               R"("})");
  auto ge_since = rpc.WaitResponse("ge_since");
  REQUIRE(ge_since.has_value());
  CHECK((*ge_since)["success"].get<bool>() == true);
  CHECK((*ge_since)["data"]["entries"].get<glz::generic::array_t>().size() ==
        all_entries.size() - 1);

  rpc.SendLine(R"({"id":"ge_bad","type":"get_entries","since":"no_such_id"})");
  auto ge_bad = rpc.WaitResponse("ge_bad");
  REQUIRE(ge_bad.has_value());
  CHECK((*ge_bad)["success"].get<bool>() == false);

  rpc.SendLine(R"({"id":"gt","type":"get_tree"})");
  auto gt = rpc.WaitResponse("gt");
  REQUIRE(gt.has_value());
  CHECK((*gt)["success"].get<bool>() == true);
  CHECK((*gt)["data"]["leafId"].get<std::string>() == leaf_id);
  REQUIRE(!(*gt)["data"]["tree"].get<glz::generic::array_t>().empty());

  // 3. bash emits bash_execution_update events with id + delta before response.
  rpc.SendLine(
      R"({"id":"b_stream","type":"bash","command":"printf 'alpha\\n'; printf 'beta\\n' >&2"})");
  std::vector<glz::generic> bash_events;
  auto b_resp = rpc.WaitResponse("b_stream", &bash_events);
  REQUIRE(b_resp.has_value());
  CHECK((*b_resp)["success"].get<bool>() == true);
  std::string joined_deltas;
  std::size_t update_count = 0;
  for (const auto& ev : bash_events) {
    if (ev.is_object() && ev.get_object().contains("type") &&
        ev["type"].get<std::string>() == "bash_execution_update") {
      ++update_count;
      CHECK(ev["id"].get<std::string>() == "b_stream");
      joined_deltas += ev["delta"].get<std::string>();
    }
  }
  CHECK(update_count >= 1);
  CHECK(joined_deltas.find("alpha") != std::string::npos);
  CHECK(joined_deltas.find("beta") != std::string::npos);

  // 4. compact emits estimatedTokensAfter & details on both event & response.
  rpc.SendLine(R"({"id":"cmp","type":"compact"})");
  std::vector<glz::generic> cmp_events;
  auto cmp = rpc.WaitResponse("cmp", &cmp_events);
  REQUIRE(cmp.has_value());
  CHECK((*cmp)["success"].get<bool>() == true);
  CHECK((*cmp)["data"]["estimatedTokensAfter"].get<double>() > 0.0);
  CHECK((*cmp)["data"]["details"].is_object());

  bool saw_compaction_end = false;
  for (const auto& ev : cmp_events) {
    if (ev.is_object() && ev.get_object().contains("type") &&
        ev["type"].get<std::string>() == "compaction_end") {
      saw_compaction_end = true;
      CHECK(ev["result"]["estimatedTokensAfter"].get<double>() > 0.0);
      CHECK(ev["result"]["details"].is_object());
    }
  }
  CHECK(saw_compaction_end);

  CHECK(rpc.CloseAndWait() == 0);
}
