#include "pike/frontend/DaemonServer.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/AcpServer.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {
namespace {

namespace fs = std::filesystem;

enum class ProbeResult : std::uint8_t {
  kAbsentOrStale = 0,
  kLiveDaemon,
};

ProbeResult ProbeExistingSocket(const std::string& socket_path) {
  std::error_code ec;
  if (!fs::exists(fs::path{socket_path}, ec) || ec) {
    return ProbeResult::kAbsentOrStale;
  }
  sockaddr_un addr{};
  if (socket_path.size() >= sizeof(addr.sun_path)) {
    return ProbeResult::kAbsentOrStale;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);

  const int probe_fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (probe_fd < 0) {
    return ProbeResult::kAbsentOrStale;
  }
  const int rc = ::connect(probe_fd, reinterpret_cast<const sockaddr*>(&addr),
                           sizeof(addr));
  const int saved = errno;
  (void)::close(probe_fd);
  if (rc == 0 || saved == EAGAIN || saved == EINPROGRESS) {
    return ProbeResult::kLiveDaemon;
  }
  return ProbeResult::kAbsentOrStale;
}

}  // namespace

struct DaemonServer::Impl {
  enum class ClientProtocol : std::uint8_t {
    kUndetermined = 0,
    kAcp,
    kNativeChannel,
  };

  struct ClientConn {
    int fd{-1};
    bool write_armed{false};
    ClientProtocol protocol{ClientProtocol::kUndetermined};
    std::string read_buf{};
    std::string write_buf{};
    std::unique_ptr<AcpServer> acp{};
    pike::session::SessionCoordinator* coordinator{nullptr};
    pike::session::ReadModelSubscription sub{};
  };

  pike::session::WorkspaceEngine& engine;
  std::vector<pike::ai::ModelInfo> available_models;
  Config config;
  std::string socket_path{};
  int listen_fd{-1};
  std::unordered_map<int, std::unique_ptr<ClientConn>> clients{};
  pike::OpId idle_timer_id{0};
  bool stopped{false};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  Impl(pike::session::WorkspaceEngine& eng,
       std::vector<pike::ai::ModelInfo> models, Config cfg,
       std::string resolved_socket)
      : engine(eng),
        available_models(std::move(models)),
        config(std::move(cfg)),
        socket_path(std::move(resolved_socket)) {}

  ~Impl() { Stop(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void CancelIdleTimer() {
    if (idle_timer_id != 0) {
      (void)engine.Loop().CancelTimer(idle_timer_id);
      idle_timer_id = 0;
    }
  }

  void ArmIdleTimerIfEligible() {
    if (stopped || !config.idle_timeout.has_value()) {
      return;
    }
    if (!clients.empty()) {
      CancelIdleTimer();
      return;
    }
    if (idle_timer_id != 0) {
      return;
    }
    const auto delay = *config.idle_timeout;
    const std::shared_ptr<bool> alive_ref = alive;
    idle_timer_id =
        engine.Loop().ScheduleTimerAfter(delay, [this, alive_ref]() {
          if (!*alive_ref || stopped) {
            return;
          }
          idle_timer_id = 0;
          if (!clients.empty()) {
            return;
          }
          if (engine.HasActiveRuns()) {
            ArmIdleTimerIfEligible();
            return;
          }
          auto cb = config.on_idle_shutdown;
          Stop();
          if (cb) {
            cb();
          }
        });
  }

  void Stop() {
    if (stopped) {
      return;
    }
    stopped = true;
    *alive = false;
    CancelIdleTimer();

    std::vector<int> fds;
    fds.reserve(clients.size());
    for (const auto& [fd, _] : clients) {
      fds.push_back(fd);
    }
    for (const int fd : fds) {
      CloseClient(fd);
    }
    clients.clear();

    if (listen_fd >= 0) {
      (void)engine.Loop().RemoveFd(listen_fd);
      (void)::close(listen_fd);
      listen_fd = -1;
    }
    if (!socket_path.empty()) {
      (void)::unlink(socket_path.c_str());
    }
  }

  void UpdateClientInterest(ClientConn& conn) {
    if (conn.fd < 0) {
      return;
    }
    const bool want_write = !conn.write_buf.empty();
    if (want_write == conn.write_armed) {
      return;
    }
    conn.write_armed = want_write;
    const std::uint32_t ev =
        EPOLLIN | (want_write ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
    (void)engine.Loop().ModifyFd(conn.fd, ev);
  }

  void FlushClient(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    while (!conn.write_buf.empty()) {
      const ssize_t n =
          ::send(conn.fd, conn.write_buf.data(), conn.write_buf.size(),
                 MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n > 0) {
        conn.write_buf.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        UpdateClientInterest(conn);
        return;
      }
      CloseClient(fd);
      return;
    }
    UpdateClientInterest(conn);
  }

  void SendToClient(int fd, std::string_view json_line) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    it->second->write_buf.append(json_line);
    it->second->write_buf.push_back('\n');
    FlushClient(fd);
  }

  void CloseClient(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    it->second->sub.Reset();
    it->second->acp.reset();
    (void)engine.Loop().RemoveFd(fd);
    (void)::close(fd);
    clients.erase(it);
    ArmIdleTimerIfEligible();
  }

  void HandleNativeLine(int fd, ClientConn& conn, std::string_view line) {
    auto parsed = ParseDaemonClientFrame(line);
    if (!parsed.has_value()) {
      SendToClient(fd,
                   SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                       .ok = false,
                       .error_code = "ParseError",
                       .error_message = parsed.error().message,
                   }}));
      return;
    }
    bool should_close = false;
    std::visit(
        [this, fd, &conn, &should_close](const auto& frame) {
          using T = std::decay_t<decltype(frame)>;
          if constexpr (std::is_same_v<T, DaemonClientAttach>) {
            conn.sub.Reset();
            auto opened = engine.OpenSession(frame.spec);
            if (!opened.has_value()) {
              SendToClient(
                  fd, SerializeDaemonServerFrame(
                          DaemonServerFrame{DaemonServerAttached{
                              .ok = false,
                              .error_code = std::string{pike::ErrorCodeName(
                                  opened.error().code)},
                              .error_message = opened.error().message,
                          }}));
              return;
            }
            conn.coordinator = *opened;
            const pike::session::ReadModelBase snap =
                conn.coordinator->Snapshot();
            std::vector<std::string> tools;
            if (auto* pipe = engine.GetSessionPipeline(snap.session_id);
                pipe != nullptr) {
              tools = pipe->ActiveToolNames();
            }
            SendToClient(fd, SerializeDaemonServerFrame(
                                 DaemonServerFrame{DaemonServerAttached{
                                     .ok = true,
                                     .snapshot = snap,
                                     .available_models = available_models,
                                     .active_tools = std::move(tools),
                                 }}));
            const std::shared_ptr<bool> alive_ref = alive;
            bool skip_initial_base = true;
            conn.sub = conn.coordinator->Subscribe(
                256, [this, alive_ref, fd, skip_initial_base](
                         const pike::session::ReadModelEvent& ev) mutable {
                  if (!*alive_ref) {
                    return;
                  }
                  if (skip_initial_base &&
                      std::holds_alternative<pike::session::ReadModelBase>(
                          ev)) {
                    skip_initial_base = false;
                    return;
                  }
                  skip_initial_base = false;
                  SendToClient(fd, SerializeDaemonServerFrame(DaemonServerFrame{
                                       DaemonServerEvent{.event = ev}}));
                  if (const auto* p =
                          std::get_if<pike::session::ReadModelPatch>(&ev);
                      p != nullptr &&
                      std::holds_alternative<pike::session::RunFinished>(
                          p->payload)) {
                    ArmIdleTimerIfEligible();
                  }
                });
          } else if constexpr (std::is_same_v<T, DaemonClientCommand>) {
            if (conn.coordinator == nullptr) {
              SendToClient(
                  fd,
                  SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                      .req_id = frame.req_id,
                      .ok = false,
                      .error_code = "InvalidArgument",
                      .error_message = "client has not attached to a session",
                  }}));
              return;
            }
            const auto st = conn.coordinator->Submit(frame.command);
            if (!st.has_value()) {
              SendToClient(
                  fd,
                  SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                      .req_id = frame.req_id,
                      .ok = false,
                      .error_code =
                          std::string{pike::ErrorCodeName(st.error().code)},
                      .error_message = st.error().message,
                  }}));
              return;
            }
            SendToClient(fd, SerializeDaemonServerFrame(
                                 DaemonServerFrame{DaemonServerAck{
                                     .req_id = frame.req_id,
                                     .ok = true,
                                 }}));
          } else if constexpr (std::is_same_v<T, DaemonClientDetach>) {
            should_close = true;
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled client frame");
          }
        },
        *parsed);
    if (should_close) {
      CloseClient(fd);
    }
  }

  void DispatchClientLine(int fd, std::string_view line) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.protocol == ClientProtocol::kUndetermined) {
      if (IsNativeChannelFirstLine(line)) {
        conn.protocol = ClientProtocol::kNativeChannel;
      } else {
        conn.protocol = ClientProtocol::kAcp;
        const std::shared_ptr<bool> alive_ref = alive;
        conn.acp = std::make_unique<AcpServer>(
            engine, available_models,
            [this, alive_ref, fd](std::string_view out_line) {
              if (*alive_ref) {
                SendToClient(fd, out_line);
              }
            });
      }
    }
    if (conn.protocol == ClientProtocol::kAcp) {
      conn.acp->HandleLine(line);
    } else {
      HandleNativeLine(fd, conn, line);
    }
  }

  void OnClientEvents(int fd, std::uint32_t events) {
    if ((events & EPOLLOUT) != 0U) {
      FlushClient(fd);
    }
    if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0U) {
      char buf[16384];
      while (clients.contains(fd)) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
          ClientConn& conn = *clients[fd];
          conn.read_buf.append(buf, static_cast<std::size_t>(n));
          while (clients.contains(fd)) {
            ClientConn& cur = *clients[fd];
            const std::size_t nl = cur.read_buf.find('\n');
            if (nl == std::string::npos) {
              break;
            }
            std::string line = cur.read_buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') {
              line.pop_back();
            }
            cur.read_buf.erase(0, nl + 1);
            if (!line.empty()) {
              DispatchClientLine(fd, line);
            }
          }
          continue;
        }
        if (n == 0) {
          CloseClient(fd);
          return;
        }
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        CloseClient(fd);
        return;
      }
    }
  }

  void AcceptPendingClients() {
    while (listen_fd >= 0) {
      const int client_fd =
          ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (client_fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      CancelIdleTimer();
      auto conn = std::make_unique<ClientConn>();
      conn->fd = client_fd;
      clients.emplace(client_fd, std::move(conn));

      const std::shared_ptr<bool> alive_ref = alive;
      if (!engine.Loop()
               .RegisterFd(client_fd, EPOLLIN,
                           [this, alive_ref, client_fd](std::uint32_t ev) {
                             if (*alive_ref) {
                               OnClientEvents(client_fd, ev);
                             }
                           })
               .has_value()) {
        clients.erase(client_fd);
        (void)::close(client_fd);
      }
    }
  }
};

DaemonServer::DaemonServer(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

DaemonServer::~DaemonServer() = default;

pike::Result<std::unique_ptr<DaemonServer>> DaemonServer::Start(
    pike::session::WorkspaceEngine& engine,
    std::vector<pike::ai::ModelInfo> available_models, Config config) {
  std::string resolved_sock = config.socket_path;
  if (resolved_sock.empty()) {
    PIKE_ASSIGN_OR_RETURN(std::string rt_dir,
                          pike::config::ResolveRuntimeDir());
    resolved_sock = pike::config::DaemonSocketPath(rt_dir);
  } else {
    resolved_sock = pike::config::ResolvePath(resolved_sock);
  }

  sockaddr_un addr{};
  if (resolved_sock.size() >= sizeof(addr.sun_path)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "daemon socket path exceeds maximum sun_path length: " + resolved_sock);
  }

  std::error_code ec;
  const fs::path parent = fs::path{resolved_sock}.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot create daemon runtime directory '" +
                            parent.string() + "': " + ec.message());
    }
    (void)::chmod(parent.c_str(), 0700);
  }

  if (ProbeExistingSocket(resolved_sock) == ProbeResult::kLiveDaemon) {
    return pike::Fail(
        pike::ErrorCode::kAlreadyExists,
        "pike daemon is already listening on '" + resolved_sock + "'");
  }
  (void)::unlink(resolved_sock.c_str());

  const int fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"failed to create daemon socket: "} + std::strerror(errno));
  }

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, resolved_sock.c_str(), resolved_sock.size() + 1);

  const mode_t old_umask = ::umask(0077);
  const int bind_rc =
      ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  const int bind_err = errno;
  (void)::umask(old_umask);

  if (bind_rc != 0) {
    (void)::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to bind daemon socket '" + resolved_sock +
                          "': " + std::strerror(bind_err));
  }
  (void)::chmod(resolved_sock.c_str(), 0600);

  if (::listen(fd, 32) != 0) {
    const int saved = errno;
    (void)::close(fd);
    (void)::unlink(resolved_sock.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"failed to listen on daemon socket: "} +
                          std::strerror(saved));
  }

  auto impl =
      std::make_unique<Impl>(engine, std::move(available_models),
                             std::move(config), std::move(resolved_sock));
  impl->listen_fd = fd;
  Impl* raw = impl.get();
  const std::shared_ptr<bool> alive_ref = impl->alive;

  const pike::Status reg =
      engine.Loop().RegisterFd(fd, EPOLLIN, [raw, alive_ref](std::uint32_t) {
        if (*alive_ref) {
          raw->AcceptPendingClients();
        }
      });
  if (!reg.has_value()) {
    impl->listen_fd = -1;
    (void)::close(fd);
    (void)::unlink(raw->socket_path.c_str());
    return std::unexpected(reg.error());
  }

  impl->ArmIdleTimerIfEligible();
  return std::unique_ptr<DaemonServer>{new DaemonServer(std::move(impl))};
}

std::string_view DaemonServer::SocketPath() const noexcept {
  return impl_->socket_path;
}

std::size_t DaemonServer::ConnectedClientCount() const noexcept {
  return impl_->clients.size();
}

void DaemonServer::Stop() { impl_->Stop(); }

int RunDaemonForeground(FrontendRuntime& runtime, DaemonServer::Config config) {
  pike::EventLoop& loop = runtime.Loop();
  const pike::OpId done_op = loop.CreateOp();
  bool finished = false;
  auto finish = [&]() {
    if (!finished) {
      finished = true;
      loop.Complete(done_op);
    }
  };

  const auto prev_idle_cb = std::move(config.on_idle_shutdown);
  config.on_idle_shutdown = [&]() {
    if (prev_idle_cb) {
      prev_idle_cb();
    }
    finish();
  };

  auto server = DaemonServer::Start(runtime.Engine(), runtime.AvailableModels(),
                                    std::move(config));
  if (!server.has_value()) {
    const std::string err = pike::FormatError(server.error());
    std::fwrite(err.data(), 1, err.size(), stderr);
    std::fputc('\n', stderr);
    return 1;
  }

  sigset_t mask{};
  sigset_t prev_mask{};
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  int sig_fd = -1;
  const bool mask_set = (::sigprocmask(SIG_BLOCK, &mask, &prev_mask) == 0);
  if (mask_set) {
    sig_fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd >= 0) {
      (void)loop.RegisterFd(sig_fd, EPOLLIN, [sig_fd, &finish](std::uint32_t) {
        signalfd_siginfo info{};
        while (::read(sig_fd, &info, sizeof(info)) > 0) {
        }
        finish();
      });
    }
  }

  if (!finished) {
    (void)loop.RunUntil(done_op,
                        pike::EventLoop::Now() + std::chrono::hours{24 * 365});
  }

  (*server)->Stop();
  if (sig_fd >= 0) {
    (void)loop.RemoveFd(sig_fd);
    (void)::close(sig_fd);
  }
  if (mask_set) {
    (void)::sigprocmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  return 0;
}

}  // namespace pike::frontend
