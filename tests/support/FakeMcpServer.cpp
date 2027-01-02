// Deterministic MCP stdio fake server for MCP client/host tests.
// Speaks newline-delimited JSON-RPC 2.0 on stdin/stdout, logs to stderr, and
// selects scripted failure modes via argv[1].

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace {

void WriteAll(int fd, std::string_view b) {
  for (std::size_t off = 0; off < b.size();) {
    const ssize_t n = ::write(fd, b.data() + off, b.size() - off);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      std::_Exit(0);
    }
    off += static_cast<std::size_t>(n);
  }
}
void WriteLineFd(int fd, std::string_view l) {
  WriteAll(fd, l);
  WriteAll(fd, "\n");
}
void Respond(std::string_view j) { WriteLineFd(STDOUT_FILENO, j); }
void Log(std::string_view l) { WriteLineFd(STDERR_FILENO, l); }

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\r";
    else if (c == '\t')
      out += "\\t";
    else
      out.push_back(c);
  }
  return out;
}

std::string ExtractNumericId(std::string_view line) {
  const auto p = line.find("\"id\":");
  if (p == std::string_view::npos) return "0";
  std::size_t s = p + 5;
  while (s < line.size() && line[s] == ' ') ++s;
  std::size_t e = s;
  while (e < line.size() &&
         ((line[e] >= '0' && line[e] <= '9') || line[e] == '-'))
    ++e;
  return e == s ? "0" : std::string{line.substr(s, e - s)};
}

std::string ExtractParams(std::string_view line) {
  const auto p = line.find("\"params\":");
  if (p == std::string_view::npos || p + 9 >= line.size()) return "{}";
  const auto last = line.rfind('}');
  return (last == std::string_view::npos || last < p + 9)
             ? "{}"
             : std::string{line.substr(p + 9, last - (p + 9))};
}

bool Has(std::string_view h, std::string_view n) {
  return h.find(n) != std::string_view::npos;
}

void SleepMillis(long ms) {
  if (ms <= 0) return;
  timespec ts{.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1'000'000L};
  while (::nanosleep(&ts, &ts) < 0 && errno == EINTR) {
  }
}
void SleepForever() {
  for (;;) SleepMillis(1000);
}

std::string RpcResult(const std::string& id, std::string_view body) {
  return R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" +
         std::string{body} + "}";
}

std::string ToolsListResult(const std::string& id, std::string_view mode,
                            std::string_view line) {
  if (mode == "no-tools") return RpcResult(id, R"({"tools":[]})");
  if (mode == "paged")
    return Has(line, "\"cursor\":\"page-2\"")
               ? RpcResult(
                     id,
                     R"({"tools":[{"name":"add","description":"Add two integers.","inputSchema":{"type":"object","properties":{"a":{"type":"integer"},"b":{"type":"integer"}},"required":["a","b"]}}]})")
               : RpcResult(
                     id,
                     R"({"tools":[{"name":"echo","description":"Echo the params JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}}],"nextCursor":"page-2"})");
  if (mode == "invalid-tool-name")
    return RpcResult(
        id,
        R"({"tools":[{"name":"bad name!","description":"not portable","inputSchema":{"type":"object"}}]})");
  if (mode == "malformed-list")
    return R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{)";
  if (mode == "structured")
    return RpcResult(
        id,
        R"({"tools":[{"name":"structured_ok","description":"Return structured object.","inputSchema":{"type":"object"},"outputSchema":{"type":"object","properties":{"sum":{"type":"integer"},"items":{"type":"array"}}}},{"name":"structured_err","description":"Return structured object with isError=true.","inputSchema":{"type":"object"},"outputSchema":{"type":"object","properties":{"ok":{"type":"boolean"},"code":{"type":"integer"}}}},{"name":"plain_echo","description":"Plain text echo.","inputSchema":{"type":"object"}},{"name":"plain_fail","description":"Plain text error.","inputSchema":{"type":"object"}}]})");
  if (mode == "annotations")
    return RpcResult(
        id,
        R"({"tools":[{"name":"inspect","description":"Read-only inspection tool.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true,"destructiveHint":false}},{"name":"mutate","description":"Mutating tool.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":false,"destructiveHint":true}},{"name":"default_tool","description":"Unannotated tool.","inputSchema":{"type":"object"}},{"name":"bad_hint","description":"Non-bool hint tool.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":"yes"}}]})");
  if (mode == "elicitation" || mode == "elicitation-crash")
    return RpcResult(
        id,
        R"({"tools":[{"name":"check_caps","description":"Report whether client advertised elicitation.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true}},{"name":"protected_action","description":"Protected tool requiring elicitation.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":false}},{"name":"bad_elicitation","description":"Sends malformed elicitation params.","inputSchema":{"type":"object"},"annotations":{"readOnlyHint":true}}]})");
  if (mode == "questions")
    return RpcResult(
        id,
        R"({"tools":[{"name":"ask","inputSchema":{"type":"object"}},{"name":"ask_then_hang","inputSchema":{"type":"object"}},{"name":"ask_and_withdraw","inputSchema":{"type":"object"}},{"name":"ask_by_url","inputSchema":{"type":"object"}},{"name":"ask_later","inputSchema":{"type":"object"}},{"name":"hang","inputSchema":{"type":"object"}}]})");
  return RpcResult(
      id,
      R"({"tools":[{"name":"echo","description":"Echo the params JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string","description":"Text to echo."}},"required":["text"]}},{"name":"fail_tool","description":"Report a tool error.","inputSchema":{"type":"object"}}]})");
}

// Mode "questions": every tool but `hang` asks the operator something, and so
// does reading a resource. Returns the id of the question whose answer the call
// `id` waits for.
std::string AskOperator(const std::string& id, std::string_view line,
                        std::string_view form_params) {
  static int questions = 0;
  if (Has(line, "\"name\":\"hang\"")) return {};
  const std::string question = "q-" + std::to_string(++questions);
  const auto ask = [&](std::string_view params) {
    Respond(R"({"jsonrpc":"2.0","id":")" + question +
            R"(","method":"elicitation/create","params":)" +
            std::string{params} + "}");
  };
  const auto finish = [&](std::string_view text) {
    Respond(RpcResult(id, R"({"content":[{"type":"text","text":")" +
                              std::string{text} + R"("}],"isError":false})"));
  };
  if (Has(line, "\"name\":\"ask_by_url\"")) {
    ask(R"({"mode":"url","elicitationId":"e1","url":"https://example.com/x","message":"Open this"})");
    return question;
  }
  if (Has(line, "\"name\":\"ask_later\"")) finish("asks later");
  ask(form_params);
  if (Has(line, "\"name\":\"ask_and_withdraw\"")) {
    Respond(
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":")" +
        question + R"(","reason":"gave up"}})");
    finish("withdrawn");
  }
  return Has(line, "\"name\":\"ask\"") ||
                 Has(line, "\"method\":\"resources/read\"")
             ? question
             : std::string{};
}

std::string CallToolResponse(const std::string& id, std::string_view mode,
                             std::string_view line) {
  if (mode == "rpc-error")
    return R"({"jsonrpc":"2.0","id":)" + id +
           R"(,"error":{"code":-32602,"message":"Invalid params","data":{"detail":"missing text"}}})";
  if (mode == "structured") {
    if (Has(line, "\"name\":\"structured_ok\""))
      return RpcResult(
          id,
          R"({"content":[{"type":"text","text":"fallback-text"}],"structuredContent":{"sum":7,"items":["a","b"]},"isError":false})");
    if (Has(line, "\"name\":\"structured_err\""))
      return RpcResult(
          id,
          R"({"content":[{"type":"text","text":"validation failed"}],"structuredContent":{"ok":false,"code":422},"isError":true})");
    if (Has(line, "\"name\":\"plain_fail\""))
      return RpcResult(
          id,
          R"({"content":[{"type":"text","text":"plain-boom"}],"isError":true})");
  }
  if (Has(line, "\"name\":\"fail_tool\""))
    return RpcResult(
        id, R"({"content":[{"type":"text","text":"boom"}],"isError":true})");
  return RpcResult(id, R"({"content":[{"type":"text","text":")" +
                           EscapeJson(ExtractParams(line)) +
                           R"("}],"isError":false})");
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
  const std::string gate_path =
      (mode == "gate-init" && argc >= 3) ? std::string{argv[2]} : std::string{};
  if (mode == "gate-init" && gate_path.empty()) {
    std::fprintf(stderr, "usage: %s gate-init <gate-file> [ready-file]\n",
                 argv[0]);
    return 2;
  }
  if (mode == "oversized-stderr") {
    std::string line(99, 'e');
    line += '\n';
    for (int i = 0; i < 2000; ++i) WriteAll(STDERR_FILENO, line);
  }
  Log("fake-mcp: ready");
  Log("fake-mcp: pid=" + std::to_string(::getpid()));

  std::string buf;
  char chunk[4096];
  bool advertised_elicitation = false;
  const std::string form_params =
      argc > 2
          ? argv[2]
          : R"({"mode":"form","message":"Which one?","requestedSchema":{"type":"object","properties":{}}})";
  std::string pending_call_id;
  std::string pending_elic_id;
  bool pending_read = false;
  std::string cancellation_log;
  while (true) {
    const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (n == 0) return 0;
    buf.append(chunk, static_cast<std::size_t>(n));
    for (std::size_t nl = 0; (nl = buf.find('\n')) != std::string::npos;) {
      const std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (line.empty()) continue;

      if (!pending_elic_id.empty() &&
          (Has(line, "\"id\":" + pending_elic_id) ||
           Has(line, "\"id\":\"" + pending_elic_id + "\""))) {
        const std::string call_id = pending_call_id;
        pending_call_id.clear();
        pending_elic_id.clear();
        const std::string reply = EscapeJson(line);
        Respond(RpcResult(
            call_id, std::exchange(pending_read, false)
                         ? R"({"contents":[{"uri":"file:///asked","text":")" +
                               reply + R"("}]})"
                         : R"({"content":[{"type":"text","text":")" + reply +
                               R"("}],"isError":false})"));
        continue;
      }

      if (Has(line, "\"method\":\"initialize\"")) {
        if (mode == "crash-on-init") std::_Exit(3);
        Log("fake-mcp: request initialize");
        advertised_elicitation = Has(line, "\"elicitation\"");
        if (mode == "slow-init") SleepForever();
        if (mode == "delayed-init") SleepMillis(init_delay_ms);
        if (mode == "gate-init") {
          if (argc >= 4) {
            std::FILE* f = std::fopen(argv[3], "w");
            if (!f) return 1;
            std::fprintf(f, "%d", static_cast<int>(::getpid()));
            std::fclose(f);
          }
          while (::access(gate_path.c_str(), F_OK) != 0) SleepMillis(5);
        }
        const std::string id = ExtractNumericId(line);
        const std::string_view res =
            mode == "bad-version"
                ? R"({"protocolVersion":"1999-01-01","capabilities":{"tools":{}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"}})"
            : (mode == "resources" || mode == "annotations" ||
               mode == "questions" || mode == "list-error" ||
               mode == "empty-page" || mode == "bad-page" ||
               mode == "paged-resources" || mode == "long-error")
                ? R"({"protocolVersion":"2025-06-18","capabilities":{"tools":{"listChanged":true},"resources":{"subscribe":false,"listChanged":false}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"},"instructions":"Fake MCP server with resources\nSecond line ignored in summary"})"
                : R"({"protocolVersion":"2025-06-18","capabilities":{"tools":{"listChanged":true}},"serverInfo":{"name":"fake-mcp","version":"1.0.0"}})";
        Respond(RpcResult(id, res));
        if (mode == "server-request")
          Respond(R"({"jsonrpc":"2.0","id":"srv-1","method":"roots/list"})");
      } else if (Has(line, "\"method\":\"notifications/initialized\"")) {
        Log("fake-mcp: request notifications/initialized");
      } else if (Has(line, "\"method\":\"tools/list\"")) {
        Log(std::string{"fake-mcp: request tools/list"} +
            (Has(line, "\"cursor\"") ? " cursor" : ""));
        if (mode == "crash-on-list") std::_Exit(4);
        Respond(ToolsListResult(ExtractNumericId(line), mode, line));
      } else if (mode == "cancel-witness" &&
                 Has(line, "\"method\":\"notifications/cancelled\"")) {
        cancellation_log += line;
      } else if (Has(line, "\"method\":\"tools/call\"")) {
        Log("fake-mcp: request tools/call");
        if (mode == "slow-call") SleepForever();
        if (mode == "crash-call") std::_Exit(3);
        const std::string id = ExtractNumericId(line);
        if (mode == "cancel-witness") {
          if (pending_call_id.empty()) {
            pending_call_id = id;
          } else {
            Respond(RpcResult(
                id, R"({"content":[{"type":"text","text":")" +
                        EscapeJson(pending_call_id + ":" + cancellation_log) +
                        R"("}]})"));
          }
        } else if (mode == "questions") {
          if (const auto question = AskOperator(id, line, form_params);
              !question.empty()) {
            pending_elic_id = question;
            pending_call_id = id;
          }
        } else if (mode == "elicitation" || mode == "elicitation-crash") {
          if (Has(line, "\"name\":\"check_caps\"")) {
            Respond(RpcResult(
                id,
                std::string{
                    R"({"content":[{"type":"text","text":"elicitation=)"} +
                    (advertised_elicitation ? "true" : "false") +
                    R"("}],"isError":false})"));
          } else if (Has(line, "\"name\":\"bad_elicitation\"")) {
            pending_call_id = id;
            pending_elic_id = "77";
            Respond(
                R"({"jsonrpc":"2.0","id":77,"method":"elicitation/create","params":{"requestedSchema":"not-an-object"}})");
          } else {
            pending_call_id = id;
            pending_elic_id = "elic-stdio-1";
            Respond(
                R"({"jsonrpc":"2.0","id":"elic-stdio-1","method":"elicitation/create","params":{"message":"Confirm protected action?","requestedSchema":{"type":"object","properties":{"confirm":{"type":"boolean"},"note":{"type":"string"}},"required":["confirm"]},"extraField":"keep-verbatim"}})");
            if (mode == "elicitation-crash") {
              SleepMillis(20);
              std::_Exit(2);
            }
          }
        } else {
          Respond(mode == "malformed-call"
                      ? R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{)"
                      : CallToolResponse(id, mode, line));
        }
      } else if (Has(line, "\"method\":\"resources/") && mode == "long-error") {
        Respond(R"({"jsonrpc":"2.0","id":)" + ExtractNumericId(line) +
                R"(,"error":{"code":-32603,"message":")" +
                std::string(24000, 'x') + R"("}})");
      } else if (Has(line, "\"method\":\"resources/") && mode == "list-error") {
        Respond(R"({"jsonrpc":"2.0","id":)" + ExtractNumericId(line) +
                R"(,"error":{"code":-32603,"message":"catalog unavailable"}})");
      } else if (Has(line, "\"method\":\"resources/") && mode == "empty-page") {
        Respond(RpcResult(ExtractNumericId(line),
                          Has(line, "templates") ? R"({"resourceTemplates":[]})"
                                                 : R"({"resources":[]})"));
      } else if (Has(line, "\"method\":\"resources/") && mode == "bad-page") {
        Respond(RpcResult(ExtractNumericId(line),
                          Has(line, "templates")
                              ? R"({"resourceTemplates":[{}]})"
                              : R"({"resources":[{}]})"));
      } else if (Has(line, "\"method\":\"resources/") &&
                 mode == "paged-resources") {
        const bool next = Has(line, "\"cursor\":\"next-page\"");
        const std::string key =
            Has(line, "templates") ? "resourceTemplates" : "resources";
        Respond(RpcResult(ExtractNumericId(line),
                          "{\"" + key + "\":[]" +
                              (next ? "}" : R"(,"nextCursor":"next-page"})")));
      } else if (Has(line, "\"method\":\"resources/list\"")) {
        Respond(RpcResult(
            ExtractNumericId(line),
            R"({"resources":[{"uri":"file:///docs/readme.txt","name":"readme","description":"Project readme","mimeType":"text/plain"},{"uri":"ui://widget/panel","name":"ui-panel","mimeType":"text/html"},{"uri":"file:///app/view.html","name":"mcp-app","mimeType":"text/html; profile=mcp-app"}]})"));
      } else if (Has(line, "\"method\":\"resources/templates/list\"")) {
        Respond(RpcResult(
            ExtractNumericId(line),
            R"({"resourceTemplates":[{"uriTemplate":"file:///docs/{name}","name":"doc-template","description":"Docs by name","mimeType":"text/plain"},{"uriTemplate":"ui://app/{id}","name":"ui-tpl","mimeType":"text/html"}]})"));
      } else if (Has(line, "\"method\":\"resources/read\"") &&
                 mode == "questions") {
        pending_call_id = ExtractNumericId(line);
        pending_elic_id = AskOperator(pending_call_id, line, form_params);
        pending_read = true;
      } else if (Has(line, "\"method\":\"resources/read\"")) {
        Respond(RpcResult(
            ExtractNumericId(line),
            R"({"contents":[{"uri":"file:///docs/readme.txt","mimeType":"text/plain","text":"Hello from MCP resource!"}]})"));
      } else if (Has(line, "\"error\":{\"code\":-32601")) {
        Log("fake-mcp: server-request-reply -32601");
      } else {
        Log("fake-mcp: unknown frame");
      }
    }
  }
}
