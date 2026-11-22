#pragma once

#include "pike/support/EventLoop.hpp"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <netinet/in.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::testing {

// Response script served for one fully received HTTP request.
struct HttpResponseScript {
  int status{200};
  std::string status_text{"OK"};
  std::vector<std::pair<std::string, std::string>> headers{};
  // Body bytes delivered progressively; chunk_delays_ms[i] is the delay
  // before chunk i (default 0 when the list is shorter than chunks).
  std::vector<std::string> chunks{};
  std::vector<int> chunk_delays_ms{};
  // When true, the server deliberately never responds nor closes, so the
  // peer's timeout and cancellation paths can be exercised.
  bool hang{false};
  // When true, an "HTTP/1.1 100 Continue" interim block is written before
  // the final response block, so clients must not mistake the interim
  // status line and (empty) header set for the final response headers.
  bool send_100_continue_first{false};
};

// Deterministic single-threaded HTTP/1.1 peer bound to 127.0.0.1:<ephemeral>
// and driven entirely by the test's EventLoop. Fully received requests are
// dispatched to `handler`; scripted response chunks are written from reactor
// timers so concurrent transfers genuinely interleave on one epoll reactor.
//
// Responses are close-delimited (no Content-Length); the connection closes
// after the final chunk so curl completes the body at EOF.
class LoopbackHttpServer {
 public:
  using RequestHandler =
      std::function<HttpResponseScript(std::string_view request)>;

  LoopbackHttpServer(EventLoop& loop, RequestHandler handler)
      : loop_(loop), handler_(std::move(handler)) {
    listen_fd_ =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int one = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
            0 ||
        ::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) !=
        0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    (void)loop_.RegisterFd(listen_fd_, EPOLLIN,
                           [this](std::uint32_t) { AcceptReady(); });
  }

  ~LoopbackHttpServer() {
    if (listen_fd_ >= 0) {
      (void)loop_.RemoveFd(listen_fd_);
      ::close(listen_fd_);
    }
    for (const auto& [fd, conn] : conns_) {
      if (conn.chunk_timer != 0) {
        (void)loop_.CancelTimer(conn.chunk_timer);
      }
      (void)loop_.RemoveFd(fd);
      ::close(fd);
    }
  }

  LoopbackHttpServer(const LoopbackHttpServer&) = delete;
  LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

  [[nodiscard]] bool ok() const { return listen_fd_ >= 0; }
  [[nodiscard]] std::uint16_t port() const { return port_; }
  [[nodiscard]] std::string BaseUrl() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }
  [[nodiscard]] std::size_t ConnectionCount() const { return conns_.size(); }

 private:
  struct Connection {
    int fd{-1};
    std::string received{};
    bool responded{false};
    bool closing{false};
    bool watching_out{false};
    bool chunk_timer_armed{false};
    OpId chunk_timer{0};
    HttpResponseScript script{};
    std::size_t next_chunk{0};
    int elapsed_delay_ms{0};
    std::string pending_write{};
  };

  using ConnIt = std::map<int, Connection>::iterator;

  void AcceptReady() {
    while (true) {
      const int fd =
          ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        break;  // EAGAIN: no more pending connections.
      }
      conns_.emplace(fd, Connection{.fd = fd});
      (void)loop_.RegisterFd(fd, EPOLLIN, [this, fd](std::uint32_t events) {
        ConnReady(fd, events);
      });
    }
  }

  static std::size_t RequestEnd(const std::string& received) {
    const auto header_end = received.find("\r\n\r\n");
    if (header_end == std::string::npos) {
      return std::string::npos;
    }
    std::size_t content_length = 0;
    const auto len_pos = received.find("Content-Length:");
    if (len_pos != std::string::npos && len_pos < header_end) {
      const auto value_begin = received.find_first_not_of(' ', len_pos + 15);
      if (value_begin != std::string::npos && value_begin < header_end) {
        const auto value_end = received.find("\r\n", value_begin);
        const std::string digits =
            received.substr(value_begin, value_end - value_begin);
        content_length =
            static_cast<std::size_t>(std::strtol(digits.c_str(), nullptr, 10));
      }
    }
    return header_end + 4 + content_length;
  }

  void ConnReady(int fd, std::uint32_t events) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) {
      return;
    }
    Connection& conn = it->second;

    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConn(it);
      return;
    }

    bool peer_eof = false;
    bool recv_error = false;
    if ((events & EPOLLIN) != 0) {
      char buf[4096];
      while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
          conn.received.append(buf, static_cast<std::size_t>(n));
          continue;
        }
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n == 0) {
          peer_eof = true;
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
          recv_error = true;
        }
        break;
      }
    }

    if (!conn.responded) {
      const std::size_t end = RequestEnd(conn.received);
      if (end != std::string::npos && conn.received.size() >= end) {
        conn.responded = true;
        conn.script = handler_(std::string_view{conn.received}.substr(0, end));
        conn.received.clear();
        if (conn.script.hang) {
          return;  // Deliberately keep the connection open and silent.
        }
        BeginResponse(it);
        return;
      }
    }

    if (peer_eof || recv_error) {
      CloseConn(it);
      return;
    }
    if (!conn.responded || conn.script.hang) {
      return;
    }
    if ((events & EPOLLOUT) != 0) {
      PumpWrite(it);
    }
  }

  void BeginResponse(ConnIt it) {
    Connection& conn = it->second;
    std::string head;
    if (conn.script.send_100_continue_first) {
      head += "HTTP/1.1 100 Continue\r\n\r\n";
    }
    head += "HTTP/1.1 " + std::to_string(conn.script.status) + " " +
            conn.script.status_text + "\r\n";
    bool has_content_type = false;
    for (const auto& [name, value] : conn.script.headers) {
      if (name == "Content-Type") {
        has_content_type = true;
      }
      head += name + ": " + value + "\r\n";
    }
    if (!has_content_type) {
      head += "Content-Type: application/octet-stream\r\n";
    }
    head += "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
    conn.pending_write = std::move(head);
    PumpWrite(it);  // Response headers leave immediately.
  }

  // Writes pending bytes; on EAGAIN arms EPOLLOUT and stalls the chunk queue
  // until the socket drains. When the pending buffer empties, closes the
  // connection if the script is exhausted, otherwise schedules the next
  // scripted chunk.
  void PumpWrite(ConnIt it) {
    Connection& conn = it->second;
    while (!conn.pending_write.empty()) {
      const ssize_t n = ::send(conn.fd, conn.pending_write.data(),
                               conn.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        conn.pending_write.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (!conn.watching_out) {
          (void)loop_.ModifyFd(conn.fd, EPOLLIN | EPOLLOUT);
          conn.watching_out = true;
        }
        return;
      }
      CloseConn(it);
      return;
    }
    if (conn.watching_out) {
      (void)loop_.ModifyFd(conn.fd, EPOLLIN);
      conn.watching_out = false;
    }
    if (conn.closing) {
      CloseConn(it);
      return;
    }
    if (!conn.chunk_timer_armed) {
      ScheduleNextChunk(it);
    }
  }

  void ScheduleNextChunk(ConnIt it) {
    Connection& conn = it->second;
    if (conn.next_chunk >= conn.script.chunks.size()) {
      conn.closing = true;
      PumpWrite(it);
      return;
    }
    const std::size_t i = conn.next_chunk;
    if (i < conn.script.chunk_delays_ms.size()) {
      conn.elapsed_delay_ms += conn.script.chunk_delays_ms[i];
    }
    const int fd = conn.fd;
    const int delay = conn.elapsed_delay_ms;
    conn.next_chunk += 1;
    conn.chunk_timer_armed = true;
    conn.chunk_timer = loop_.ScheduleTimerAfter(
        EventLoop::Milliseconds{delay}, [this, fd, i] { SendChunk(fd, i); });
  }

  void SendChunk(int fd, std::size_t chunk_index) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) {
      return;
    }
    Connection& conn = it->second;
    conn.chunk_timer_armed = false;
    conn.chunk_timer = 0;
    if (chunk_index < conn.script.chunks.size()) {
      conn.pending_write += conn.script.chunks[chunk_index];
    }
    PumpWrite(it);
  }

  void CloseConn(ConnIt it) {
    if (it->second.chunk_timer != 0) {
      (void)loop_.CancelTimer(it->second.chunk_timer);
      it->second.chunk_timer = 0;
    }
    (void)loop_.RemoveFd(it->first);
    ::close(it->first);
    conns_.erase(it);
  }

  EventLoop& loop_;
  RequestHandler handler_;
  int listen_fd_{-1};
  std::uint16_t port_{0};
  std::map<int, Connection> conns_{};
};

}  // namespace pike::testing
