#include "McpOAuthLoopback.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

constexpr std::string_view kCallbackPage =
    "<!doctype html><html><body><h1>Authorization complete</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kFailurePage =
    "<!doctype html><html><body><h1>Authorization failed</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kNotFoundPage =
    "<!doctype html><html><body><p>Not found.</p></body></html>";
constexpr std::size_t kMaxLoopbackRequestBytes = std::size_t{32} * 1024;
constexpr std::size_t kMaxLoopbackConnections = 16;

struct QueryPair {
  std::string key{};
  std::string value{};
};

int HexValue(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

Result<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
    } else if (c != '%') {
      out.push_back(c);
    } else if (i + 2U >= text.size()) {
      return Fail(ErrorCode::kParseError,
                  "truncated percent escape in '" + std::string{text} + "'");
    } else {
      const int hi = HexValue(text[i + 1U]);
      const int lo = HexValue(text[i + 2U]);
      if (hi < 0 || lo < 0) {
        return Fail(ErrorCode::kParseError,
                    "invalid percent escape in '" + std::string{text} + "'");
      }
      out.push_back(static_cast<char>((hi << 4) | lo));
      i += 2U;
    }
  }
  return out;
}

Result<std::vector<QueryPair>> ParseQuery(std::string_view query) {
  std::vector<QueryPair> pairs;
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view entry = query.substr(
        start,
        amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!entry.empty()) {
      const std::size_t equals = entry.find('=');
      const std::string_view raw_key = entry.substr(0, equals);
      const std::string_view raw_value = equals == std::string_view::npos
                                             ? std::string_view{}
                                             : entry.substr(equals + 1);
      PIKE_ASSIGN_OR_RETURN(std::string key, PercentDecode(raw_key));
      PIKE_ASSIGN_OR_RETURN(std::string value, PercentDecode(raw_value));
      pairs.push_back(
          QueryPair{.key = std::move(key), .value = std::move(value)});
    }
    if (amp == std::string_view::npos) {
      break;
    }
    start = amp + 1;
  }
  return pairs;
}

std::string_view QueryValue(const std::vector<QueryPair>& pairs,
                            std::string_view key) {
  for (const QueryPair& pair : pairs) {
    if (pair.key == key) {
      return pair.value;
    }
  }
  return {};
}

std::string ResponsePage(int status, std::string_view status_text,
                         std::string_view body) {
  std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
  response.append(status_text);
  response += "\r\nContent-Type: text/html; charset=utf-8\r\n";
  response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  response += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  response.append(body);
  return response;
}

}  // namespace

Result<std::unique_ptr<LoopbackListener>> LoopbackListener::Bind(
    pike::EventLoop& loop) {
  auto listener = std::make_unique<LoopbackListener>(PassKey{}, loop);
  pike::UniqueFd fd{
      ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!fd) {
    return Fail(ErrorCode::kIoError,
                "cannot create the OAuth loopback socket: " +
                    std::string{std::strerror(errno)});
  }
  int one = 1;
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(fd.Get(), reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::listen(fd.Get(), 8) != 0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError,
                "cannot bind the OAuth loopback listener to 127.0.0.1: " +
                    std::string{std::strerror(saved)});
  }
  socklen_t length = sizeof(address);
  if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&address), &length) !=
      0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError, "cannot read the OAuth loopback port: " +
                                         std::string{std::strerror(saved)});
  }
  const int raw_fd = fd.Get();
  listener->listen_fd_ = std::move(fd);
  listener->port_ = ntohs(address.sin_port);
  const Status registered = loop.RegisterFd(
      raw_fd, EPOLLIN,
      [raw = listener.get()](std::uint32_t) { raw->AcceptReady(); });
  if (!registered.has_value()) {
    (void)listener->listen_fd_.Close();
    return std::unexpected(registered.error());
  }
  return listener;
}

LoopbackListener::LoopbackListener(PassKey, pike::EventLoop& loop)
    : loop_(loop) {}

LoopbackListener::~LoopbackListener() { CloseSockets(); }

std::string LoopbackListener::RedirectUri() const {
  return "http://127.0.0.1:" + std::to_string(port_) + "/callback";
}

void LoopbackListener::StartWaitForCode(pike::EventLoop::Deadline deadline,
                                        std::string_view expected_state,
                                        CodeCallback on_complete) {
  expected_state_ = std::string{expected_state};
  on_complete_ = std::move(on_complete);
  waiting_ = true;
  deadline_timer_ = loop_.ScheduleTimer(deadline, [this]() {
    deadline_timer_ = 0;
    if (!waiting_) {
      return;
    }
    Finish(
        Fail(ErrorCode::kTimeout,
             "timed out waiting for the OAuth redirect on " + RedirectUri()));
  });
}

void LoopbackListener::CancelWait() {
  if (!waiting_) {
    return;
  }
  Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
}

void LoopbackListener::CloseListener() noexcept {
  if (listen_fd_.Valid()) {
    (void)loop_.RemoveFd(listen_fd_.Get());
    (void)listen_fd_.Close();
  }
}

void LoopbackListener::CloseConnection(int fd) noexcept {
  const auto it = connections_.find(fd);
  if (it == connections_.end()) {
    return;
  }
  (void)loop_.RemoveFd(fd);
  connections_.erase(it);
}

void LoopbackListener::CloseSockets() noexcept {
  if (deadline_timer_ != 0) {
    (void)loop_.CancelTimer(deadline_timer_);
    deadline_timer_ = 0;
  }
  CloseListener();
  while (!connections_.empty()) {
    CloseConnection(connections_.begin()->first);
  }
}

void LoopbackListener::Finish(Result<std::string> result) {
  if (!waiting_) {
    return;
  }
  waiting_ = false;
  CloseSockets();
  CodeCallback cb = std::move(on_complete_);
  if (cb) {
    cb(std::move(result));
  }
}

void LoopbackListener::MaybeComplete() {
  if (!waiting_ || (!code_.has_value() && !failure_.has_value())) {
    return;
  }
  for (const auto& [fd, conn] : connections_) {
    (void)fd;
    if (conn.responded && !conn.pending_write.empty()) {
      return;
    }
  }
  if (failure_.has_value()) {
    Finish(std::unexpected(*failure_));
    return;
  }
  if (!code_.has_value()) {
    Finish(Fail(ErrorCode::kInternal,
                "OAuth loopback listener completed without authorization "
                "code"));
    return;
  }
  Finish(*code_);
}

void LoopbackListener::SetFailure(pike::Error error) {
  if (!failure_.has_value()) {
    failure_ = std::move(error);
  }
  CloseListener();
}

void LoopbackListener::Respond(int fd, int status, std::string_view status_text,
                               std::string_view body) {
  const auto it = connections_.find(fd);
  if (it == connections_.end()) {
    return;
  }
  it->second.responded = true;
  it->second.pending_write = ResponsePage(status, status_text, body);
  Flush(fd);
}

void LoopbackListener::Flush(int fd) {
  const auto it = connections_.find(fd);
  if (it == connections_.end()) {
    return;
  }
  Connection& conn = it->second;
  while (!conn.pending_write.empty()) {
    const ssize_t n = ::send(conn.fd.Get(), conn.pending_write.data(),
                             conn.pending_write.size(), MSG_NOSIGNAL);
    if (n > 0) {
      conn.pending_write.erase(0, static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EAGAIN) {
      (void)loop_.ModifyFd(conn.fd.Get(), EPOLLIN | EPOLLOUT);
      return;
    }
    CloseConnection(fd);
    return;
  }
  CloseConnection(fd);
  MaybeComplete();
}

void LoopbackListener::HandleCallback(int fd, std::string_view target) {
  const std::size_t question = target.find('?');
  const std::string_view path = target.substr(0, question);
  if (path != "/callback") {
    Respond(fd, 404, "Not Found", kNotFoundPage);
    return;
  }
  const std::string_view query = question == std::string_view::npos
                                     ? std::string_view{}
                                     : target.substr(question + 1);
  auto pairs = ParseQuery(query);
  if (!pairs.has_value()) {
    SetFailure(MakeError(
        ErrorCode::kAuthError,
        "OAuth redirect has a malformed query: " + pairs.error().message));
    Respond(fd, 400, "Bad Request", kFailurePage);
    return;
  }

  const std::string_view error = QueryValue(*pairs, "error");
  if (!error.empty()) {
    std::string message = "authorization server returned error '";
    message.append(error);
    message += "'";
    const std::string_view description =
        QueryValue(*pairs, "error_description");
    if (!description.empty()) {
      message += ": ";
      message.append(description);
    }
    SetFailure(MakeError(ErrorCode::kAuthError, std::move(message)));
    Respond(fd, 200, "OK", kFailurePage);
    return;
  }

  const std::string_view state = QueryValue(*pairs, "state");
  if (state != expected_state_) {
    SetFailure(
        MakeError(ErrorCode::kAuthError,
                  "OAuth redirect state does not match the authorization "
                  "request"));
    Respond(fd, 400, "Bad Request", kFailurePage);
    return;
  }
  const std::string_view code = QueryValue(*pairs, "code");
  if (code.empty()) {
    SetFailure(MakeError(ErrorCode::kProtocolError,
                         "OAuth redirect is missing the authorization code"));
    Respond(fd, 400, "Bad Request", kFailurePage);
    return;
  }

  code_ = std::string{code};
  CloseListener();
  Respond(fd, 200, "OK", kCallbackPage);
}

void LoopbackListener::ConnectionReady(int fd, std::uint32_t events) {
  const auto it = connections_.find(fd);
  if (it == connections_.end()) {
    return;
  }
  if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
    CloseConnection(fd);
    return;
  }
  if ((events & EPOLLIN) != 0) {
    bool peer_closed = false;
    bool request_too_large = false;
    std::array<char, 4096> buffer{};
    while (true) {
      const ssize_t n = ::recv(fd, buffer.data(), buffer.size(), 0);
      if (n > 0) {
        const auto take = static_cast<std::size_t>(n);
        if (it->second.received.size() + take > kMaxLoopbackRequestBytes) {
          const std::size_t room =
              kMaxLoopbackRequestBytes > it->second.received.size()
                  ? (kMaxLoopbackRequestBytes - it->second.received.size())
                  : std::size_t{0};
          it->second.received.append(buffer.data(), room);
          request_too_large = true;
          break;
        }
        it->second.received.append(buffer.data(), take);
        continue;
      }
      if (n == 0) {
        peer_closed = true;
      }
      break;
    }
    if (!it->second.responded) {
      const std::size_t header_end = it->second.received.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        const std::string_view request{it->second.received.data(), header_end};
        const std::size_t line_end = request.find("\r\n");
        const std::string_view request_line = request.substr(0, line_end);
        const std::size_t first_space = request_line.find(' ');
        const std::size_t second_space =
            first_space == std::string_view::npos
                ? std::string_view::npos
                : request_line.find(' ', first_space + 1);
        const bool is_get = first_space != std::string_view::npos &&
                            request_line.substr(0, first_space) == "GET";
        if (!is_get || second_space == std::string_view::npos) {
          Respond(fd, 405, "Method Not Allowed", kNotFoundPage);
          return;
        }
        const std::string_view target = request_line.substr(
            first_space + 1, second_space - first_space - 1);
        HandleCallback(fd, target);
        return;
      }
      if (request_too_large) {
        Respond(fd, 431, "Request Header Fields Too Large", kFailurePage);
        return;
      }
    }
    if (peer_closed || request_too_large) {
      CloseConnection(fd);
      return;
    }
  }
  if ((events & EPOLLOUT) != 0) {
    Flush(fd);
  }
}

void LoopbackListener::AcceptReady() {
  while (listen_fd_.Valid()) {
    pike::UniqueFd fd{::accept4(listen_fd_.Get(), nullptr, nullptr,
                                SOCK_NONBLOCK | SOCK_CLOEXEC)};
    if (!fd) {
      return;
    }
    if (connections_.size() >= kMaxLoopbackConnections) {
      continue;
    }
    const int raw_fd = fd.Get();
    connections_.emplace(raw_fd, Connection{.fd = std::move(fd)});
    const Status registered =
        loop_.RegisterFd(raw_fd, EPOLLIN, [this, raw_fd](std::uint32_t events) {
          ConnectionReady(raw_fd, events);
        });
    if (!registered.has_value()) {
      CloseConnection(raw_fd);
    }
  }
}

}  // namespace pike::tools::detail
