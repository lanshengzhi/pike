// Deterministic standalone MCP Streamable-HTTP server used by the Print Mode
// end-to-end tests. It runs in its own process (the Print Mode test blocks
// while pike runs), binds 127.0.0.1:<ephemeral>, prints `url=<base>/mcp` on
// stdout, and serves a minimal 2025-06-18 session: initialize,
// notifications/initialized, tools/list, tools/call over SSE, and DELETE.
//
// argv[1] selects a mode:
//   normal   no authentication
//   refresh  requires Bearer e2e-fresh-token and serves /token with a
//            refresh_token grant so an expired stored credential is refreshed
//
// JSON frames are hand-written literals so the server is an independent
// source of truth for the client's protocol implementation.

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr std::string_view kSessionId = "e2e-session";
constexpr std::string_view kFreshToken = "e2e-fresh-token";
constexpr std::string_view kRefreshToken = "e2e-refresh-token";

struct Request {
  std::string method{};
  std::string target{};
  std::string body{};
  std::string headers{};
};

std::string Lower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                         : c);
  }
  return out;
}

std::string HeaderValue(const std::string& headers, std::string_view name) {
  const std::string lowered = Lower(headers);
  const std::string needle = Lower(name) + ":";
  std::size_t pos = lowered.find(needle);
  if (pos == std::string::npos) {
    return {};
  }
  pos += needle.size();
  while (pos < headers.size() &&
         (headers[pos] == ' ' || headers[pos] == '\t')) {
    ++pos;
  }
  const std::size_t end = headers.find("\r\n", pos);
  return headers.substr(
      pos, end == std::string::npos ? std::string::npos : end - pos);
}

bool SendAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n =
        ::send(fd, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool WriteAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool ReadRequest(int fd, Request& request) {
  std::string buffer;
  char chunk[4096];
  std::size_t header_end = std::string::npos;
  while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      return false;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
    if (buffer.size() > 1u << 20) {
      return false;
    }
  }
  request.headers = buffer.substr(0, header_end + 2);
  const std::size_t content_length = static_cast<std::size_t>(std::strtoul(
      HeaderValue(request.headers, "content-length").c_str(), nullptr, 10));
  std::string body = buffer.substr(header_end + 4);
  while (body.size() < content_length) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      return false;
    }
    body.append(chunk, static_cast<std::size_t>(n));
  }
  request.body = std::move(body);

  const std::size_t line_end = request.headers.find("\r\n");
  const std::string_view line =
      std::string_view{request.headers}.substr(0, line_end);
  const std::size_t first = line.find(' ');
  const std::size_t second = first == std::string_view::npos
                                 ? std::string_view::npos
                                 : line.find(' ', first + 1);
  if (first == std::string_view::npos || second == std::string_view::npos) {
    return false;
  }
  request.method = std::string{line.substr(0, first)};
  request.target = std::string{line.substr(first + 1, second - first - 1)};
  return true;
}

std::string JsonString(std::string_view json, std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":\"";
  const std::size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  std::size_t start = pos + needle.size();
  std::string out;
  while (start < json.size() && json[start] != '"') {
    if (json[start] == '\\' && start + 1 < json.size()) {
      out.push_back(json[start + 1]);
      start += 2;
      continue;
    }
    out.push_back(json[start]);
    ++start;
  }
  return out;
}

std::string JsonNumber(std::string_view json, std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":";
  const std::size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return "0";
  }
  std::size_t start = pos + needle.size();
  while (start < json.size() && (json[start] < '0' || json[start] > '9')) {
    ++start;
  }
  const std::size_t digits = start;
  while (start < json.size() && json[start] >= '0' && json[start] <= '9') {
    ++start;
  }
  if (digits == start) {
    return "0";
  }
  return std::string{json.substr(digits, start - digits)};
}

std::string EscapeJson(std::string_view text) {
  std::string out;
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

// Arguments JSON from the compact tools/call params.
std::string ArgumentsOf(std::string_view body) {
  const std::size_t pos = body.find("\"arguments\":");
  if (pos == std::string_view::npos) {
    return "{}";
  }
  const std::size_t start = body.find('{', pos);
  const std::size_t end = body.rfind('}');
  if (start == std::string_view::npos || end == std::string_view::npos ||
      end <= start) {
    return "{}";
  }
  return std::string{body.substr(start, end - start - 1)};
}

std::string FormValue(std::string_view body, std::string_view key) {
  const std::string needle = std::string{key} + "=";
  std::size_t pos = 0;
  while (pos < body.size()) {
    const std::size_t end = body.find('&', pos);
    const std::string_view entry =
        body.substr(pos, end == std::string_view::npos ? std::string_view::npos
                                                       : end - pos);
    if (entry.starts_with(needle)) {
      return std::string{entry.substr(needle.size())};
    }
    if (end == std::string_view::npos) {
      break;
    }
    pos = end + 1;
  }
  return {};
}

struct Response {
  int status{200};
  std::string status_text{"OK"};
  std::string content_type{"application/json"};
  std::string body{};
  std::string session_header{};
};

Response Json(int status, std::string status_text, std::string body) {
  return Response{.status = status,
                  .status_text = std::move(status_text),
                  .content_type = "application/json",
                  .body = std::move(body)};
}

Response Empty(int status, std::string status_text) {
  return Response{.status = status,
                  .status_text = std::move(status_text),
                  .content_type = "",
                  .body = ""};
}

void SendResponse(int fd, const Response& response) {
  std::string head = "HTTP/1.1 " + std::to_string(response.status) + " " +
                     response.status_text + "\r\n";
  if (!response.content_type.empty()) {
    head += "Content-Type: " + response.content_type + "\r\n";
  }
  if (!response.session_header.empty()) {
    head += "Mcp-Session-Id: " + response.session_header + "\r\n";
  }
  head += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
  head += "Connection: close\r\n\r\n";
  head += response.body;
  (void)SendAll(fd, head);
}

Response Handle(std::string_view mode, const Request& request) {
  if (request.method == "POST" && request.target == "/token") {
    if (mode != "refresh") {
      return Empty(404, "Not Found");
    }
    if (FormValue(request.body, "grant_type") != "refresh_token" ||
        FormValue(request.body, "refresh_token") != kRefreshToken) {
      return Json(
          400, "Bad Request",
          R"({"error":"invalid_grant","error_description":"unknown refresh token"})");
    }
    return Json(200, "OK",
                R"({"access_token":")" + std::string{kFreshToken} +
                    R"(","token_type":"Bearer","refresh_token":")" +
                    std::string{kRefreshToken} +
                    R"(","expires_in":3600,"scope":"tools.read"})");
  }

  if (mode == "refresh" && HeaderValue(request.headers, "authorization") !=
                               "Bearer " + std::string{kFreshToken}) {
    Response unauthorized = Json(
        401, "Unauthorized",
        R"({"error":"invalid_token","error_description":"bearer required"})");
    unauthorized.session_header.clear();
    return unauthorized;
  }

  if (request.method == "DELETE") {
    return Empty(200, "OK");
  }
  if (request.method != "POST" || request.target != "/mcp") {
    return Empty(405, "Method Not Allowed");
  }

  const std::string rpc_method = JsonString(request.body, "method");
  const std::string id = JsonNumber(request.body, "id");
  const bool is_initialize = rpc_method == "initialize";
  if (!is_initialize &&
      HeaderValue(request.headers, "mcp-session-id") != kSessionId) {
    return Empty(404, "Not Found");
  }
  if (!is_initialize &&
      HeaderValue(request.headers, "mcp-protocol-version") != "2025-06-18") {
    return Empty(400, "Bad Request");
  }

  if (is_initialize) {
    Response response = Json(
        200, "OK",
        R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"e2e-http-mcp","version":"1.0.0"}}})");
    response.session_header = std::string{kSessionId};
    return response;
  }
  if (rpc_method.starts_with("notifications/")) {
    return Empty(202, "Accepted");
  }
  if (rpc_method == "tools/list") {
    return Json(
        200, "OK",
        R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"tools":[{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}]}})");
  }
  if (rpc_method == "tools/call") {
    const std::string result_body =
        R"({"content":[{"type":"text","text":")" +
        EscapeJson("echo:" + ArgumentsOf(request.body)) +
        R"("}],"isError":false})";
    const std::string response =
        R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" + result_body + "}";
    Response sse;
    sse.status = 200;
    sse.status_text = "OK";
    sse.content_type = "text/event-stream";
    sse.body =
        "event: message\ndata: "
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
        "progress\",\"params\":{\"progress\":1}}\n\n"
        "event: message\ndata: " +
        response + "\n\n";
    return sse;
  }
  return Json(200, "OK",
              R"({"jsonrpc":"2.0","id":)" + id +
                  R"(,"error":{"code":-32601,"message":"method not found"}})");
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "normal";

  const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd < 0) {
    return 1;
  }
  int one = 1;
  (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::listen(listen_fd, 8) != 0) {
    return 1;
  }
  socklen_t length = sizeof(address);
  if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&address),
                    &length) != 0) {
    return 1;
  }
  const std::string url =
      "url=http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
      "/mcp\n";
  (void)WriteAll(STDOUT_FILENO, url);

  while (true) {
    const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      return 0;
    }
    Request request;
    if (ReadRequest(fd, request)) {
      SendResponse(fd, Handle(mode, request));
    }
    ::close(fd);
  }
}
