// Standalone MCP Streamable-HTTP fake server for Print Mode E2E tests.
// Prints `url=<base>/mcp` on stdout and serves initialize,
// notifications/initialized, tools/list, tools/call (SSE), and DELETE.
// argv[1]: "normal" | "refresh"

#include "HttpTestRequest.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr std::string_view kSessionId = "e2e-session";
constexpr std::string_view kFreshToken = "e2e-fresh-token";
constexpr std::string_view kRefreshToken = "e2e-refresh-token";

using pike::testing::ParseRecordedRequest;
using pike::testing::RecordedHttpRequest;

bool WriteAllFd(int fd, std::string_view b, bool is_socket) {
  for (std::size_t off = 0; off < b.size();) {
    const ssize_t n =
        is_socket ? ::send(fd, b.data() + off, b.size() - off, MSG_NOSIGNAL)
                  : ::write(fd, b.data() + off, b.size() - off);
    if (n > 0)
      off += static_cast<std::size_t>(n);
    else if (!(n < 0 && errno == EINTR))
      return false;
  }
  return true;
}

bool ReadRequest(int fd, RecordedHttpRequest& req) {
  std::string buf;
  char chunk[4096];
  while (buf.find("\r\n\r\n") == std::string::npos) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) return false;
    buf.append(chunk, static_cast<std::size_t>(n));
    if (buf.size() > (1u << 20)) return false;
  }
  req = ParseRecordedRequest(buf);
  if (req.method.empty() || req.target.empty()) return false;
  const auto len = req.ContentLength();
  while (req.body.size() < len) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) return false;
    req.body.append(chunk, static_cast<std::size_t>(n));
  }
  return true;
}

std::string JsonString(std::string_view js, std::string_view k) {
  const std::string needle = "\"" + std::string{k} + "\":\"";
  const auto p = js.find(needle);
  if (p == std::string_view::npos) return {};
  std::string out;
  for (std::size_t i = p + needle.size(); i < js.size() && js[i] != '"'; ++i)
    out.push_back(js[i] == '\\' && i + 1 < js.size() ? js[++i] : js[i]);
  return out;
}

std::string JsonNumber(std::string_view js, std::string_view k) {
  const std::string needle = "\"" + std::string{k} + "\":";
  const auto p = js.find(needle);
  if (p == std::string_view::npos) return "0";
  std::size_t i = p + needle.size();
  while (i < js.size() && (js[i] < '0' || js[i] > '9')) ++i;
  const std::size_t d = i;
  while (i < js.size() && js[i] >= '0' && js[i] <= '9') ++i;
  return d == i ? "0" : std::string{js.substr(d, i - d)};
}

std::string EscapeJson(std::string_view s) {
  std::string out;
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

std::string ArgumentsOf(std::string_view body) {
  const auto p = body.find("\"arguments\":");
  if (p == std::string_view::npos) return "{}";
  const auto s = body.find('{', p), e = body.rfind('}');
  return (s != std::string_view::npos && e != std::string_view::npos && e > s)
             ? std::string{body.substr(s, e - s - 1)}
             : "{}";
}

std::string FormValue(std::string_view body, std::string_view key) {
  const std::string needle = std::string{key} + "=";
  for (std::size_t p = 0; p < body.size();) {
    const auto e = body.find('&', p);
    const auto ent = body.substr(p, e == std::string_view::npos ? e : e - p);
    if (ent.starts_with(needle)) return std::string{ent.substr(needle.size())};
    if (e == std::string_view::npos) break;
    p = e + 1;
  }
  return {};
}

struct Response {
  int status{200};
  std::string status_text{"OK"}, content_type{"application/json"}, body{},
      session_header{};
};
Response Json(int st, std::string txt, std::string body, std::string sid = {}) {
  return {st, std::move(txt), "application/json", std::move(body),
          std::move(sid)};
}
Response Empty(int st, std::string txt) {
  return {st, std::move(txt), "", "", ""};
}

void SendResponse(int fd, const Response& r) {
  std::string h =
      "HTTP/1.1 " + std::to_string(r.status) + " " + r.status_text + "\r\n";
  if (!r.content_type.empty()) h += "Content-Type: " + r.content_type + "\r\n";
  if (!r.session_header.empty())
    h += "Mcp-Session-Id: " + r.session_header + "\r\n";
  h += "Content-Length: " + std::to_string(r.body.size()) +
       "\r\nConnection: close\r\n\r\n" + r.body;
  (void)WriteAllFd(fd, h, true);
}

Response Handle(std::string_view mode, const RecordedHttpRequest& req) {
  if (req.method == "POST" && req.target == "/token") {
    if (mode != "refresh") return Empty(404, "Not Found");
    if (FormValue(req.body, "grant_type") != "refresh_token" ||
        FormValue(req.body, "refresh_token") != kRefreshToken)
      return Json(
          400, "Bad Request",
          R"({"error":"invalid_grant","error_description":"unknown refresh token"})");
    return Json(200, "OK",
                R"({"access_token":")" + std::string{kFreshToken} +
                    R"(","token_type":"Bearer","refresh_token":")" +
                    std::string{kRefreshToken} +
                    R"(","expires_in":3600,"scope":"tools.read"})");
  }
  if (mode == "refresh" &&
      req.Header("authorization") != "Bearer " + std::string{kFreshToken})
    return Json(
        401, "Unauthorized",
        R"({"error":"invalid_token","error_description":"bearer required"})");
  if (req.method == "DELETE") return Empty(200, "OK");
  if (req.method != "POST" || req.target != "/mcp")
    return Empty(405, "Method Not Allowed");

  const std::string m = JsonString(req.body, "method");
  const std::string id = JsonNumber(req.body, "id");
  const bool init = (m == "initialize");
  if (!init && req.Header("mcp-session-id") != kSessionId)
    return Empty(404, "Not Found");
  if (!init && req.Header("mcp-protocol-version") != "2025-06-18")
    return Empty(400, "Bad Request");

  if (init)
    return Json(
        200, "OK",
        R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"e2e-http-mcp","version":"1.0.0"}}})",
        std::string{kSessionId});
  if (m.starts_with("notifications/")) return Empty(202, "Accepted");
  if (m == "tools/list")
    return Json(
        200, "OK",
        R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"tools":[{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}]}})");
  if (m == "tools/call") {
    const std::string resp =
        R"({"jsonrpc":"2.0","id":)" + id +
        R"(,"result":{"content":[{"type":"text","text":")" +
        EscapeJson("echo:" + ArgumentsOf(req.body)) +
        R"("}],"isError":false}})";
    return {200, "OK", "text/event-stream",
            "event: message\ndata: "
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
            "progress\",\"params\":{\"progress\":1}}\n\n"
            "event: message\ndata: " +
                resp + "\n\n",
            ""};
  }
  return Json(200, "OK",
              R"({"jsonrpc":"2.0","id":)" + id +
                  R"(,"error":{"code":-32601,"message":"method not found"}})");
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "normal";
  const int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (lfd < 0) return 1;
  int one = 1;
  (void)::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof(addr);
  if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
      ::listen(lfd, 8) != 0 ||
      ::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
    return 1;
  (void)WriteAllFd(
      STDOUT_FILENO,
      "url=http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/mcp\n",
      false);
  while (true) {
    const int fd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    RecordedHttpRequest req;
    if (ReadRequest(fd, req)) SendResponse(fd, Handle(mode, req));
    ::close(fd);
  }
}
