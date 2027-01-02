#pragma once

#include "HttpTestRequest.hpp"
#include "pike/support/EventLoop.hpp"

#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::testing {

struct HttpResponseScript {
  int status{200};
  std::string status_text{"OK"};
  std::vector<std::pair<std::string, std::string>> headers{};
  std::vector<std::string> chunks{};
  std::vector<int> chunk_delays_ms{};
  bool hang{false};
  bool send_100_continue_first{false};
  bool keep_alive{false};
  bool keep_open_after_chunks{false};
  std::string stream_tag{};
};

// Single-threaded HTTP/1.1 loopback peer driven by EventLoop.
class LoopbackHttpServer {
 public:
  using RequestHandler =
      std::function<HttpResponseScript(std::string_view request)>;

  LoopbackHttpServer(EventLoop& loop, RequestHandler handler)
      : loop_(loop), handler_(std::move(handler)) {
    listen_fd_ =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) return;
    int one = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
        ::listen(listen_fd_, 16) != 0 ||
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) !=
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
      if (conn.chunk_timer != 0) (void)loop_.CancelTimer(conn.chunk_timer);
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
  [[nodiscard]] std::size_t TotalAcceptCount() const { return total_accepts_; }

  bool PushToStream(std::string_view tag, std::string chunk, bool close_after) {
    for (auto it = conns_.begin(); it != conns_.end(); ++it) {
      if (it->second.script.stream_tag == tag) {
        it->second.script.keep_open_after_chunks = !close_after;
        it->second.pending_write += std::move(chunk);
        PumpWrite(it);
        return true;
      }
    }
    return false;
  }

  // Writes raw HTTP bytes (e.g. a delayed status line + headers) to a live
  // connection selected by stream_tag, even if its script started with `hang`.
  bool SendRaw(std::string_view tag, std::string bytes, bool close_after) {
    for (auto it = conns_.begin(); it != conns_.end(); ++it) {
      if (it->second.script.stream_tag == tag) {
        it->second.script.hang = false;
        it->second.script.keep_open_after_chunks = !close_after;
        it->second.pending_write += std::move(bytes);
        if (close_after) it->second.closing = true;
        PumpWrite(it);
        return true;
      }
    }
    return false;
  }

 private:
  struct Connection {
    int fd{-1};
    std::string received{};
    bool responded{false}, closing{false}, watching_out{false};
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
      if (fd < 0) break;
      ++total_accepts_;
      conns_.emplace(fd, Connection{.fd = fd});
      (void)loop_.RegisterFd(
          fd, EPOLLIN, [this, fd](std::uint32_t ev) { ConnReady(fd, ev); });
    }
  }

  static std::size_t RequestEnd(const std::string& rec) {
    const auto hend = rec.find("\r\n\r\n");
    if (hend == std::string::npos) return std::string::npos;
    return hend + 4 +
           ParseRecordedRequest(std::string_view{rec}.substr(0, hend))
               .ContentLength();
  }

  bool TryDispatchRequest(ConnIt it) {
    auto& c = it->second;
    const std::size_t end = RequestEnd(c.received);
    if (end == std::string::npos || c.received.size() < end) return false;
    c.responded = true;
    const auto handler = handler_;
    c.script = handler(std::string_view{c.received}.substr(0, end));
    c.received.erase(0, end);
    if (!c.script.hang) BeginResponse(it);
    return true;
  }

  void ConnReady(int fd, std::uint32_t events) {
    const auto it = conns_.find(fd);
    if (it == conns_.end()) return;
    auto& c = it->second;
    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConn(it);
      return;
    }
    bool peer_eof = false, recv_err = false;
    if ((events & EPOLLIN) != 0) {
      char buf[4096];
      while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
          c.received.append(buf, static_cast<std::size_t>(n));
          continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0)
          peer_eof = true;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
          recv_err = true;
        break;
      }
    }
    if (!c.responded && TryDispatchRequest(it)) return;
    if (peer_eof || recv_err) {
      CloseConn(it);
      return;
    }
    if (c.responded && !c.script.hang && (events & EPOLLOUT) != 0)
      PumpWrite(it);
  }

  void BeginResponse(ConnIt it) {
    auto& c = it->second;
    std::string head =
        c.script.send_100_continue_first ? "HTTP/1.1 100 Continue\r\n\r\n" : "";
    head += "HTTP/1.1 " + std::to_string(c.script.status) + " " +
            c.script.status_text + "\r\n";
    bool has_ct = false;
    for (const auto& [k, v] : c.script.headers) {
      if (k == "Content-Type") has_ct = true;
      head += k + ": " + v + "\r\n";
    }
    if (!has_ct) head += "Content-Type: application/octet-stream\r\n";
    head += "Cache-Control: no-cache\r\n";
    if (c.script.keep_alive) {
      std::size_t total_len = 0U;
      for (const std::string& ch : c.script.chunks) total_len += ch.size();
      head += "Content-Length: " + std::to_string(total_len) + "\r\n";
      head += "Connection: keep-alive\r\n\r\n";
    } else {
      head += "Connection: close\r\n\r\n";
    }
    c.pending_write = std::move(head);
    PumpWrite(it);
  }

  void PumpWrite(ConnIt it) {
    auto& c = it->second;
    while (!c.pending_write.empty()) {
      const ssize_t n = ::send(c.fd, c.pending_write.data(),
                               c.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        c.pending_write.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (!c.watching_out) {
          (void)loop_.ModifyFd(c.fd, EPOLLIN | EPOLLOUT);
          c.watching_out = true;
        }
        return;
      }
      CloseConn(it);
      return;
    }
    if (c.watching_out) {
      (void)loop_.ModifyFd(c.fd, EPOLLIN);
      c.watching_out = false;
    }
    if (c.closing) {
      CloseConn(it);
      return;
    }
    if (!c.chunk_timer_armed) ScheduleNextChunk(it);
  }

  void ScheduleNextChunk(ConnIt it) {
    auto& c = it->second;
    if (c.next_chunk >= c.script.chunks.size()) {
      if (c.script.keep_open_after_chunks) {
        return;
      }
      if (c.script.keep_alive) {
        c.responded = false;
        c.next_chunk = 0U;
        c.elapsed_delay_ms = 0;
        c.script = {};
        if (!c.received.empty()) (void)TryDispatchRequest(it);
        return;
      }
      c.closing = true;
      PumpWrite(it);
      return;
    }
    const std::size_t i = c.next_chunk++;
    if (i < c.script.chunk_delays_ms.size())
      c.elapsed_delay_ms += c.script.chunk_delays_ms[i];
    const int fd = c.fd;
    c.chunk_timer_armed = true;
    c.chunk_timer = loop_.ScheduleTimerAfter(
        EventLoop::Milliseconds{c.elapsed_delay_ms}, [this, fd, i] {
          const auto it2 = conns_.find(fd);
          if (it2 == conns_.end()) return;
          it2->second.chunk_timer_armed = false;
          it2->second.chunk_timer = 0;
          if (i < it2->second.script.chunks.size())
            it2->second.pending_write += it2->second.script.chunks[i];
          PumpWrite(it2);
        });
  }

  void CloseConn(ConnIt it) {
    if (it->second.chunk_timer != 0)
      (void)loop_.CancelTimer(it->second.chunk_timer);
    (void)loop_.RemoveFd(it->first);
    ::close(it->first);
    conns_.erase(it);
  }

  EventLoop& loop_;
  RequestHandler handler_;
  int listen_fd_{-1};
  std::uint16_t port_{0};
  std::size_t total_accepts_{0};
  std::map<int, Connection> conns_{};
};

}  // namespace pike::testing
