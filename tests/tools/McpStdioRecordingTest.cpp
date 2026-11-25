// Record-and-replay tests for the MCP stdio transport recording seam.
//
// Recording: an opt-in record_path on McpServerConfig makes McpStdioClient
// append every framed client->server JSON-RPC message to a JSONL file (one
// {"ts":<ms>,"msg":"<frame>"} line per message). Replay: a checked-in
// recording drives the fake server's replay mode, which asserts the live
// client reproduces the recorded frames byte-for-byte and answers with the
// same canned responses, turning a captured session into a deterministic
// regression scenario with no live server.

#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/support/Version.hpp>
#include "McpProtocol.hpp"
#include "McpStdioClient.hpp"
#include "McpStdioRecorder.hpp"

#include "ToolsTestHelpers.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace {

using namespace std::chrono_literals;

using pike::tools::McpErrorKind;
using pike::tools::McpRecordedFrame;
using pike::tools::McpServerConfig;
using pike::tools::McpStdioClient;
using pike::tools::McpStdioRecorder;

std::string ServerBin() { return PIKE_FAKE_MCP_SERVER_BIN; }

std::string FixturePath(std::string_view name) {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mcp/" + std::string{name};
}

McpServerConfig Config(std::string mode, std::string name = "fake") {
  McpServerConfig config;
  config.name = std::move(name);
  config.argv = {ServerBin(), std::move(mode)};
  config.initialize_timeout = 5000ms;
  config.request_timeout = 5000ms;
  return config;
}

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-mcp-recording-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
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

std::string ReadFile(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE(file != nullptr);
  std::string content;
  char buffer[4096];
  while (const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, n);
  }
  std::fclose(file);
  return content;
}

void WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
}

bool FileExists(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return false;
  }
  std::fclose(file);
  return true;
}

bool HasLine(const std::vector<std::string>& lines, std::string_view needle) {
  for (const std::string& line : lines) {
    if (line.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

// Runs the reactor briefly so every byte already sitting in the server's
// stderr pipe is captured before diagnostics assertions.
void PumpLoop(pike::EventLoop& loop, std::chrono::milliseconds window = 5ms) {
  const pike::OpId probe = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(window,
                                [&loop, probe] { loop.Complete(probe); });
  REQUIRE(loop.RunUntil(probe, pike::EventLoop::Now() + 2s).has_value());
}

std::vector<McpRecordedFrame> ReadRecording(const std::string& path) {
  const auto frames = pike::tools::ReadMcpRecording(ReadFile(path));
  REQUIRE(frames.has_value());
  return *frames;
}

}  // namespace

TEST_CASE(
    "McpStdioRecorder writes byte-faithful JSONL with non-decreasing "
    "timestamps") {
  TempDir dir;
  McpStdioRecorder recorder;
  CHECK(!recorder.active());
  CHECK(recorder.status().has_value());

  // Disabled: recording is a no-op that never touches the filesystem.
  recorder.RecordFrame(R"({"jsonrpc":"2.0","id":1,"method":"initialize"})");
  CHECK(recorder.status().has_value());

  REQUIRE(recorder.Start(dir.Path() + "/unit.jsonl").has_value());
  CHECK(recorder.active());
  // Quotes, backslashes, and JSON escapes must survive the JSONL embedding.
  recorder.RecordFrame(
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"text":"quote \" and backslash \\ tab \t"}})");
  recorder.RecordFrame(
      R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  // A raw control byte is \u-escaped and still round-trips byte-for-byte.
  recorder.RecordFrame(std::string{"raw control \x01 byte"});
  recorder.Stop();
  CHECK(!recorder.active());
  CHECK(recorder.status().has_value());

  const std::vector<McpRecordedFrame> frames =
      ReadRecording(dir.Path() + "/unit.jsonl");
  REQUIRE(frames.size() == 3);
  CHECK(
      frames[0].msg ==
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"text":"quote \" and backslash \\ tab \t"}})");
  CHECK(frames[1].msg ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  CHECK(frames[2].msg == std::string{"raw control \x01 byte"});
  CHECK(frames[0].ts >= 0);
  for (std::size_t i = 1; i < frames.size(); ++i) {
    CHECK(frames[i].ts >= frames[i - 1].ts);
  }

  // The recorded frame content decodes through the production JSON-RPC
  // decoder: the recording is wire evidence, not a parallel encoding.
  const auto decoded = pike::tools::DecodeMcpFrame(frames[0].msg);
  REQUIRE(decoded.has_value());
  CHECK(decoded->kind == pike::tools::McpIncoming::Kind::kRequest);
  CHECK(decoded->id == "1");
  CHECK(decoded->method == "initialize");
}

TEST_CASE("McpStdioRecorder degrades on an unopenable path") {
  TempDir dir;
  WriteFile(dir.Path() + "/blocker", "occupies the name\n");
  McpStdioRecorder recorder;
  const auto started = recorder.Start(dir.Path() + "/blocker/inside.jsonl");
  REQUIRE(!started.has_value());
  CHECK(started.error().code == pike::ErrorCode::kIoError);
  CHECK(!recorder.active());
  CHECK(!recorder.status().has_value());
  CHECK(recorder.status().error().code == pike::ErrorCode::kIoError);
  CHECK(recorder.status().error().message.find("McpStdioRecorder") !=
        std::string::npos);

  // Degraded: recording becomes a no-op instead of failing its caller.
  recorder.RecordFrame(R"({"jsonrpc":"2.0","id":1})");
  recorder.Stop();
  CHECK(!FileExists(dir.Path() + "/blocker/inside.jsonl"));

  // A later successful Start recovers: the sticky error is cleared.
  REQUIRE(recorder.Start(dir.Path() + "/again.jsonl").has_value());
  recorder.RecordFrame(
      R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  recorder.Stop();
  CHECK(recorder.status().has_value());
  const std::vector<McpRecordedFrame> frames =
      ReadRecording(dir.Path() + "/again.jsonl");
  REQUIRE(frames.size() == 1);
  CHECK(frames[0].msg ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
}

TEST_CASE(
    "ReadMcpRecording parses the recording format without interpreting "
    "frames") {
  // An empty recording is zero frames, not an error.
  const auto empty = pike::tools::ReadMcpRecording("");
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  // Blank lines are tolerated; the reader stays at the recording-format
  // level: "msg" need not be JSON-RPC at all (it never interprets payloads).
  const auto parsed =
      pike::tools::ReadMcpRecording(R"({"ts":0,"msg":"not json-rpc at all"})"
                                    "\n\n"
                                    R"({"ts":3,"msg":"{\"jsonrpc\":\"2.0\"}"})"
                                    "\n");
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->size() == 2);
  CHECK((*parsed)[0].ts == 0);
  CHECK((*parsed)[0].msg == "not json-rpc at all");
  CHECK((*parsed)[1].ts == 3);
  CHECK((*parsed)[1].msg == R"({"jsonrpc":"2.0"})");

  for (const std::string_view bad : {"not json\n",
                                     R"({"ts":-1,"msg":"x"})"
                                     "\n",  // negative ts
                                     R"({"msg":"x"})"
                                     "\n",  // missing ts
                                     R"({"ts":5})"
                                     "\n"}) {  // missing msg
    CAPTURE(bad);
    const auto result = pike::tools::ReadMcpRecording(bad);
    REQUIRE(!result.has_value());
    CHECK(result.error().code == pike::ErrorCode::kParseError);
  }
}

TEST_CASE(
    "MCP stdio recording captures every framed client->server message in "
    "order") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  TempDir dir;
  const std::string record_path = dir.Path() + "/session.jsonl";
  McpServerConfig config = Config("normal");
  config.record_path = record_path;
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());

  const auto echoed =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})");
  REQUIRE(echoed.has_value());
  // Arguments carrying JSON escapes must survive the double embedding
  // (frame -> JSONL string) byte-for-byte.
  const auto tricky = pike::test::CallMcpToolSync(
      loop, client, "echo", R"({"text":"quote \" backslash \\ end"})");
  REQUIRE(tricky.has_value());
  client.Stop();

  const std::vector<McpRecordedFrame> frames = ReadRecording(record_path);
  REQUIRE(frames.size() == 5);
  // Byte-faithful to what crossed the pipe: the literals are the client
  // encoder's exact output, duplicated here as an independent source of
  // truth (the FakeMcpServer discipline).
  CHECK(
      frames[0].msg ==
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":")"} +
          std::string{pike::kVersion} + R"("}}})");
  CHECK(frames[1].msg ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  CHECK(frames[2].msg == R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
  CHECK(
      frames[3].msg ==
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}})");
  CHECK(
      frames[4].msg ==
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"text":"quote \" backslash \\ end"}}})");
  // Milliseconds since session start, monotonically non-decreasing.
  CHECK(frames[0].ts >= 0);
  for (std::size_t i = 1; i < frames.size(); ++i) {
    CHECK(frames[i].ts >= frames[i - 1].ts);
  }
  // Every recorded line is one complete JSON-RPC frame per the production
  // decoder; the ids prove the frames are whole messages, not pipe chunks.
  const std::string_view expected_methods[] = {
      "initialize", "notifications/initialized", "tools/list", "tools/call",
      "tools/call"};
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto decoded = pike::tools::DecodeMcpFrame(frames[i].msg);
    REQUIRE(decoded.has_value());
    CHECK(decoded->method == expected_methods[i]);
  }
  const auto first = pike::tools::DecodeMcpFrame(frames[0].msg);
  REQUIRE(first.has_value());
  CHECK(first->id_kind == pike::tools::McpIdKind::kNumber);
  CHECK(first->id == "1");
}

TEST_CASE(
    "MCP stdio recording captures a request even when the server never "
    "answers") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  TempDir dir;
  const std::string record_path = dir.Path() + "/hung.jsonl";
  McpServerConfig config = Config("slow-call");
  config.record_path = record_path;
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());

  const auto called =
      pike::test::CallMcpToolSync(loop, client, "echo", "{}", 80ms);
  REQUIRE(!called.has_value());
  CHECK(called.error().kind == McpErrorKind::kTimeout);
  CHECK(client.Running());
  client.Stop();

  // The tools/call frame reached the wire and is recorded (and flushed)
  // even though no response ever arrives: the recording is the evidence of
  // what pike sent before the session hung.
  const std::vector<McpRecordedFrame> frames = ReadRecording(record_path);
  REQUIRE(frames.size() == 4);
  const auto decoded = pike::tools::DecodeMcpFrame(frames[3].msg);
  REQUIRE(decoded.has_value());
  CHECK(decoded->method == "tools/call");
  CHECK(decoded->id == "3");
  for (std::size_t i = 1; i < frames.size(); ++i) {
    CHECK(frames[i].ts >= frames[i - 1].ts);
  }
}

TEST_CASE(
    "MCP stdio recording is disabled by default with no file side effects") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  TempDir dir;
  McpServerConfig config = Config("normal");
  // record_path stays at its default: recording is off.
  CHECK(config.record_path.empty());
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());

  // The session behaves identically to one without the seam.
  const auto echoed =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})");
  REQUIRE(echoed.has_value());
  CHECK(echoed->content_text == R"({"name":"echo","arguments":{"text":"hi"}})");
  client.Stop();
  CHECK(!client.Running());
  CHECK(client.Tools().size() == 2);
  PumpLoop(loop);
  CHECK(HasLine(client.StderrLines(), "fake-mcp: request tools/call"));

  // Nothing was opened or written anywhere this test owns.
  CHECK(!FileExists(dir.Path() + "/session.jsonl"));
}

TEST_CASE("MCP stdio recording failures degrade without breaking the session") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  TempDir dir;
  WriteFile(dir.Path() + "/blocked", "a regular file, not a directory\n");
  McpServerConfig config = Config("normal");
  config.record_path = dir.Path() + "/blocked/session.jsonl";  // ENOTDIR.
  const auto started = pike::test::StartMcpStdioSync(loop, client, config);
  REQUIRE(started.has_value());
  CHECK(client.Running());

  const auto echoed =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})");
  REQUIRE(echoed.has_value());
  CHECK(echoed->content_text == R"({"name":"echo","arguments":{"text":"hi"}})");
  client.Stop();
}

TEST_CASE(
    "A replayed transcript that no longer matches the client fails loudly") {
  // Corrupt one frame of the checked-in transcript: a client whose wire
  // behavior drifted from the recording must fail the replay, not pass it
  // silently. This is the signal that makes a recording a regression net.
  std::string transcript =
      ReadFile(FixturePath("recorded_client_transcript.jsonl"));
  const std::string version_token = "__PIKE_VERSION__";
  const std::size_t ver_pos = transcript.find(version_token);
  REQUIRE(ver_pos != std::string::npos);
  transcript.replace(ver_pos, version_token.size(), pike::kVersion);
  // The recorded tools/list id, frame 3 of 4, still escaped inside the
  // JSONL "msg" string. Drift it to an id no client would ever send.
  const std::string needle = R"x(\"id\":2)x";
  const std::string drifted = R"x(\"id\":9)x";  // No client ever sends id 9.
  const std::size_t id_pos = transcript.find(needle);
  REQUIRE(id_pos != std::string::npos);
  transcript.replace(id_pos, needle.size(), drifted);
  TempDir dir;
  const std::string corrupt_path = dir.Path() + "/drifted.jsonl";
  WriteFile(corrupt_path, transcript);

  pike::EventLoop loop;
  McpStdioClient client(loop);
  McpServerConfig config = Config("replay", "drifted");
  config.argv.push_back(corrupt_path);
  const auto started = pike::test::StartMcpStdioSync(loop, client, config);
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kTransportClosed);
  CHECK(started.error().message.find("exited with code 5") !=
        std::string::npos);
  CHECK(!client.Running());

  PumpLoop(loop);
  CHECK(HasLine(client.StderrLines(), "replay mismatch 3/4"));
  client.Stop();
}

TEST_CASE("A recorded MCP stdio transcript replays without a live server") {
  // The checked-in transcript pins what the client sends during a full
  // session: initialize -> notifications/initialized -> tools/list ->
  // tools/call. It must itself parse as a recording.
  const std::string fixture_path =
      FixturePath("recorded_client_transcript.jsonl");
  std::string raw_transcript = ReadFile(fixture_path);
  const std::string version_token = "__PIKE_VERSION__";
  const std::size_t ver_pos = raw_transcript.find(version_token);
  REQUIRE(ver_pos != std::string::npos);
  raw_transcript.replace(ver_pos, version_token.size(), pike::kVersion);
  TempDir dir;
  const std::string transcript_path = dir.Path() + "/recorded.jsonl";
  WriteFile(transcript_path, raw_transcript);

  const std::vector<McpRecordedFrame> transcript =
      ReadRecording(transcript_path);
  REQUIRE(transcript.size() == 4);
  const std::string_view expected_methods[] = {
      "initialize", "notifications/initialized", "tools/list", "tools/call"};
  for (std::size_t i = 0; i < transcript.size(); ++i) {
    const auto decoded = pike::tools::DecodeMcpFrame(transcript[i].msg);
    REQUIRE(decoded.has_value());
    CHECK(decoded->method == expected_methods[i]);
  }
  for (std::size_t i = 1; i < transcript.size(); ++i) {
    CHECK(transcript[i].ts >= transcript[i - 1].ts);
  }

  // Replay: the fake server asserts the live client reproduces the recorded
  // frames byte-for-byte, in order, and answers each request, so the
  // client-side state transitions of the recorded session (handshake +
  // tools/list + a tool call) reproduce with no live server.
  pike::EventLoop loop;
  McpStdioClient client(loop);
  McpServerConfig config = Config("replay", "recorded");
  config.argv.push_back(transcript_path);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());
  CHECK(client.Running());
  CHECK(client.Info().name == "fake-mcp");
  CHECK(client.Info().version == "1.0.0");
  CHECK(client.Info().protocol_version == "2025-06-18");
  REQUIRE(client.Tools().size() == 2);
  CHECK(client.Tools()[0].name == "echo");
  CHECK(client.Tools()[1].name == "fail_tool");

  const auto echoed =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})");
  REQUIRE(echoed.has_value());
  CHECK(echoed->content_text == R"({"name":"echo","arguments":{"text":"hi"}})");

  client.Stop(500ms);
  PumpLoop(loop);
  const std::vector<std::string>& diagnostics = client.StderrLines();
  CHECK(HasLine(diagnostics, "replay match 4/4"));
  CHECK(!HasLine(diagnostics, "replay mismatch"));
}
