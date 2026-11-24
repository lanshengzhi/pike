// Deterministic MCP stdio fake server used by the MCP client tests.
//
// It speaks newline-delimited JSON-RPC 2.0 over its own stdin/stdout exactly
// like a real MCP server, writes structured diagnostics to stderr, and has
// scripted failure modes selected by argv[1]. Frames are hand-written string
// literals on purpose: they are an independent source of truth for the
// client's encoder, not a round trip through the production code.

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace {

constexpr const char* kReadyBanner = "fake-mcp: ready";

void WriteAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      std::_Exit(0);  // The client is gone.
    }
    offset += static_cast<std::size_t>(n);
  }
}

void WriteLineFd(int fd, std::string_view line) {
  WriteAll(fd, line);
  WriteAll(fd, "\n");
}

void Respond(std::string_view json) { WriteLineFd(STDOUT_FILENO, json); }

void Log(std::string_view line) { WriteLineFd(STDERR_FILENO, line); }

std::string EscapeJson(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char c : text) {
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
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

// Extracts the request id digits ("id":3). The client only sends numeric ids.
std::string ExtractNumericId(std::string_view line) {
  const std::size_t pos = line.find("\"id\":");
  if (pos == std::string_view::npos) {
    return "0";
  }
  std::size_t start = pos + 5;
  while (start < line.size() && line[start] == ' ') {
    ++start;
  }
  std::size_t end = start;
  while (end < line.size() &&
         ((line[end] >= '0' && line[end] <= '9') || line[end] == '-')) {
    ++end;
  }
  if (end == start) {
    return "0";
  }
  return std::string{line.substr(start, end - start)};
}

// Extracts the raw params object text. The client always emits "params" as the
// last member of a request, so everything after it up to the closing brace of
// the request is exactly the params JSON.
std::string ExtractParams(std::string_view line) {
  const std::size_t pos = line.find("\"params\":");
  if (pos == std::string_view::npos) {
    return "{}";
  }
  const std::size_t start = pos + 9;
  if (start >= line.size()) {
    return "{}";
  }
  const std::size_t last = line.rfind('}');
  if (last == std::string_view::npos || last < start) {
    return "{}";
  }
  return std::string{line.substr(start, last - start)};
}

bool Contains(std::string_view haystack, std::string_view needle) {
  return haystack.find(needle) != std::string_view::npos;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decodes one JSON string body (the text after the opening quote, up to the
// first unescaped closing quote). Recordings embed JSON-RPC frames as JSON
// strings, so replay needs the standard escapes; \uXXXX is BMP-only, which
// covers every frame the client's encoder can emit.
std::string DecodeJsonString(std::string_view body) {
  std::string out;
  std::size_t i = 0;
  while (i < body.size()) {
    const char c = body[i];
    if (c == '"') {
      break;
    }
    if (c != '\\' || i + 1 >= body.size()) {
      out.push_back(c);
      ++i;
      continue;
    }
    const char escape = body[i + 1];
    i += 2;
    switch (escape) {
      case '"':
      case '\\':
      case '/':
        out.push_back(escape);
        break;
      case 'b':
        out.push_back('\b');
        break;
      case 'f':
        out.push_back('\f');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 'r':
        out.push_back('\r');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'u': {
        if (i + 4 > body.size()) {
          return out;  // Malformed escape: stop like a closed string.
        }
        std::uint32_t code = 0;
        for (std::size_t k = 0; k < 4; ++k) {
          const int value = HexValue(body[i + k]);
          if (value < 0) {
            return out;
          }
          code = code * 16 + static_cast<std::uint32_t>(value);
        }
        i += 4;
        if (code < 0x80) {
          out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
          out.push_back(static_cast<char>(0xC0 | (code >> 6)));
          out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
          out.push_back(static_cast<char>(0xE0 | (code >> 12)));
          out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
          out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
        break;
      }
      default:
        out.push_back(escape);
        break;
    }
  }
  return out;
}

// Loads a recorded client->server transcript (the McpStdioRecorder JSONL
// format, one {"ts":N,"msg":"..."} line per frame) as the exact client
// frames in order. The "ts" pacing metadata is ignored: replay is about
// message content and order.
std::vector<std::string> LoadReplayTranscript(const char* path) {
  std::vector<std::string> frames;
  std::FILE* file = std::fopen(path, "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "fake-mcp: replay transcript not readable: %s\n",
                 path);
    std::_Exit(6);
  }
  std::string content;
  char chunk[4096];
  while (const std::size_t n = std::fread(chunk, 1, sizeof(chunk), file)) {
    content.append(chunk, n);
  }
  std::fclose(file);
  std::size_t start = 0;
  while (start <= content.size()) {
    const std::size_t newline = content.find('\n', start);
    const std::string line = newline == std::string::npos
                                 ? content.substr(start)
                                 : content.substr(start, newline - start);
    const std::size_t key = line.find("\"msg\":\"");
    if (key != std::string::npos) {
      frames.push_back(
          DecodeJsonString(std::string_view{line}.substr(key + 7)));
    }
    if (newline == std::string::npos) {
      break;
    }
    start = newline + 1;
  }
  return frames;
}

void SleepForever() {
  for (;;) {
    timespec ts{.tv_sec = 1, .tv_nsec = 0};
    (void)::nanosleep(&ts, nullptr);
  }
}

void SleepMillis(long delay_ms) {
  if (delay_ms <= 0) {
    return;
  }
  timespec ts{
      .tv_sec = delay_ms / 1000,
      .tv_nsec = (delay_ms % 1000) * 1'000'000L,
  };
  while (::nanosleep(&ts, &ts) < 0 && errno == EINTR) {
  }
}

constexpr const char* kInitializeResult =
    R"({"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{"listChanged":true}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"}}})";
constexpr const char* kResourcesInitializeResult =
    R"({"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{"listChanged":true},"resources":{"subscribe":false,"listChanged":false}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"},"instructions":"Fake MCP server with resources\nSecond line ignored in summary"}})";
constexpr const char* kBadVersionResult =
    R"({"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"1999-01-01","capabilities":{"tools":{}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"}}})";

std::string ToolsListResult(const std::string& id, std::string_view mode,
                            std::string_view line) {
  if (mode == "no-tools") {
    return R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{"tools":[]}})";
  }
  if (mode == "paged") {
    if (Contains(line, "\"cursor\":\"page-2\"")) {
      return R"({"jsonrpc":"2.0","id":)" + id +
             R"(,"result":{"tools":[{"name":"add","description":"Add two integers.","inputSchema":{"type":"object","properties":{"a":{"type":"integer"},"b":{"type":"integer"}},"required":["a","b"]}}]}})";
    }
    return R"({"jsonrpc":"2.0","id":)" + id +
           R"(,"result":{"tools":[{"name":"echo","description":"Echo the params JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}}],"nextCursor":"page-2"}})";
  }
  if (mode == "invalid-tool-name") {
    return R"({"jsonrpc":"2.0","id":)" + id +
           R"(,"result":{"tools":[{"name":"bad name!","description":"not portable","inputSchema":{"type":"object"}}]}})";
  }
  if (mode == "malformed-list") {
    return R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{)";
  }
  return R"({"jsonrpc":"2.0","id":)" + id +
         R"(,"result":{"tools":[{"name":"echo","description":"Echo the params JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string","description":"Text to echo."}},"required":["text"]}},{"name":"fail_tool","description":"Report a tool error.","inputSchema":{"type":"object"}}]}})";
}

std::string CallToolResponse(const std::string& id, std::string_view mode,
                             std::string_view line) {
  if (mode == "rpc-error") {
    return R"({"jsonrpc":"2.0","id":)" + id +
           R"(,"error":{"code":-32602,"message":"Invalid params","data":{"detail":"missing text"}}})";
  }
  if (Contains(line, "\"name\":\"fail_tool\"")) {
    return R"({"jsonrpc":"2.0","id":)" + id +
           R"(,"result":{"content":[{"type":"text","text":"boom"}],"isError":true}})";
  }
  // echo: reflect the whole params object back as text content, proving the
  // arguments crossed the pipe verbatim.
  const std::string params = ExtractParams(line);
  return R"({"jsonrpc":"2.0","id":)" + id +
         R"(,"result":{"content":[{"type":"text","text":")" +
         EscapeJson(params) + R"("}],"isError":false}})";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <mode>\n", argv[0]);
    return 2;
  }
  (void)std::signal(SIGPIPE, SIG_IGN);
  const std::string mode = argv[1];
  const long init_delay_ms = (mode == "delayed-init" && argc >= 3)
                                 ? std::strtol(argv[2], nullptr, 10)
                                 : 150;
  const std::string init_gate_path =
      (mode == "gate-init" && argc >= 3) ? std::string{argv[2]} : std::string{};
  if (mode == "gate-init" && init_gate_path.empty()) {
    std::fprintf(stderr, "usage: %s gate-init <gate-file>\n", argv[0]);
    return 2;
  }
  if (mode == "replay" && argc < 3) {
    std::fprintf(stderr, "usage: %s replay <transcript.jsonl>\n", argv[0]);
    return 2;
  }

  if (mode == "oversized-stderr") {
    std::string line(99, 'e');
    line += '\n';
    for (int i = 0; i < 2000; ++i) {
      WriteAll(STDERR_FILENO, line);  // ~200 KiB of diagnostics.
    }
  }
  Log(kReadyBanner);
  Log("fake-mcp: pid=" + std::to_string(::getpid()));

  // Replay mode (argv[2] = recorded transcript): assert every client frame
  // against the transcript and answer with the same canned responses as the
  // "normal" mode, so a session recorded against any server replays as a
  // deterministic regression scenario.
  const std::vector<std::string> replay_transcript =
      mode == "replay" ? LoadReplayTranscript(argv[2])
                       : std::vector<std::string>{};
  std::size_t replay_index = 0;

  std::string buffer;
  char chunk[4096];
  while (true) {
    const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return 0;
    }
    if (n == 0) {
      return 0;  // EOF: the client closed stdin.
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
    while (true) {
      const std::size_t newline = buffer.find('\n');
      if (newline == std::string::npos) {
        break;
      }
      const std::string line = buffer.substr(0, newline);
      buffer.erase(0, newline + 1);
      if (line.empty()) {
        continue;
      }

      if (mode == "replay") {
        if (replay_index >= replay_transcript.size()) {
          Log("fake-mcp: replay mismatch: client sent an extra frame");
          std::_Exit(5);
        }
        const std::string& expected = replay_transcript[replay_index];
        if (line != expected) {
          Log("fake-mcp: replay mismatch " + std::to_string(replay_index + 1) +
              "/" + std::to_string(replay_transcript.size()));
          Log("fake-mcp: expected: " + expected);
          Log("fake-mcp: received: " + line);
          std::_Exit(5);
        }
        ++replay_index;
        Log("fake-mcp: replay match " + std::to_string(replay_index) + "/" +
            std::to_string(replay_transcript.size()));
        const std::string id = ExtractNumericId(line);
        if (Contains(expected, "\"method\":\"initialize\"")) {
          std::string frame = kInitializeResult;
          const std::size_t placeholder = frame.find("%s");
          if (placeholder != std::string::npos) {
            frame.replace(placeholder, 2, id);
          }
          Respond(frame);
        } else if (Contains(expected, "\"method\":\"tools/list\"")) {
          Respond(ToolsListResult(id, "normal", line));
        } else if (Contains(expected, "\"method\":\"tools/call\"")) {
          Respond(CallToolResponse(id, "normal", line));
        }
        // notifications/initialized and anything else: no response.
        continue;
      }

      if (Contains(line, "\"method\":\"initialize\"")) {
        if (mode == "crash-on-init") {
          std::_Exit(3);
        }
        Log("fake-mcp: request initialize");
        if (mode == "slow-init") {
          SleepForever();
        }
        if (mode == "delayed-init") {
          SleepMillis(init_delay_ms);
        }
        if (mode == "gate-init") {
          while (::access(init_gate_path.c_str(), F_OK) != 0) {
            SleepMillis(5);
          }
        }
        const std::string id = ExtractNumericId(line);
        std::string frame =
            mode == "bad-version"
                ? kBadVersionResult
                : (mode == "resources" ? kResourcesInitializeResult
                                       : kInitializeResult);
        const std::size_t placeholder = frame.find("%s");
        if (placeholder != std::string::npos) {
          frame.replace(placeholder, 2, id);
        }
        Respond(frame);
        if (mode == "server-request") {
          Respond(R"({"jsonrpc":"2.0","id":"srv-1","method":"roots/list"})");
        }
        continue;
      }
      if (Contains(line, "\"method\":\"notifications/initialized\"")) {
        Log("fake-mcp: request notifications/initialized");
        continue;
      }
      if (Contains(line, "\"method\":\"tools/list\"")) {
        Log(std::string{"fake-mcp: request tools/list"} +
            (Contains(line, "\"cursor\"") ? " cursor" : ""));
        if (mode == "crash-on-list") {
          std::_Exit(4);
        }
        const std::string id = ExtractNumericId(line);
        Respond(ToolsListResult(id, mode, line));
        continue;
      }
      if (Contains(line, "\"method\":\"tools/call\"")) {
        Log("fake-mcp: request tools/call");
        if (mode == "slow-call") {
          SleepForever();
        }
        if (mode == "crash-call") {
          std::_Exit(3);
        }
        const std::string id = ExtractNumericId(line);
        if (mode == "malformed-call") {
          Respond(R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{)");
          continue;
        }
        Respond(CallToolResponse(id, mode, line));
        continue;
      }
      if (Contains(line, "\"method\":\"resources/list\"")) {
        const std::string id = ExtractNumericId(line);
        Respond(
            R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"resources":[{"uri":"file:///docs/readme.txt","name":"readme","description":"Project readme","mimeType":"text/plain"},{"uri":"ui://widget/panel","name":"ui-panel","mimeType":"text/html"},{"uri":"file:///app/view.html","name":"mcp-app","mimeType":"text/html; profile=mcp-app"}]}})");
        continue;
      }
      if (Contains(line, "\"method\":\"resources/templates/list\"")) {
        const std::string id = ExtractNumericId(line);
        Respond(
            R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"resourceTemplates":[{"uriTemplate":"file:///docs/{name}","name":"doc-template","description":"Docs by name","mimeType":"text/plain"},{"uriTemplate":"ui://app/{id}","name":"ui-tpl","mimeType":"text/html"}]}})");
        continue;
      }
      if (Contains(line, "\"method\":\"resources/read\"")) {
        const std::string id = ExtractNumericId(line);
        Respond(
            R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"contents":[{"uri":"file:///docs/readme.txt","mimeType":"text/plain","text":"Hello from MCP resource!"}]}})");
        continue;
      }
      if (Contains(line, "\"error\":{\"code\":-32601")) {
        Log("fake-mcp: server-request-reply -32601");
        continue;
      }
      Log("fake-mcp: unknown frame");
    }
  }
}
