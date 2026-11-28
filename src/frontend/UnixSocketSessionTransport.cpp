#include "pike/frontend/SessionChannel.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {
namespace {

pike::ErrorCode DecodeRemoteErrorCode(std::string_view raw) noexcept {
  if (raw.empty()) {
    return pike::ErrorCode::kInvalidArgument;
  }
  const pike::ErrorCode parsed = pike::ErrorCodeFromName(raw);
  return parsed == pike::ErrorCode::kUnknown ? pike::ErrorCode::kInvalidArgument
                                             : parsed;
}

class UnixSocketSessionTransport final : public SessionTransport {
 public:
  struct PendingRefresh {
    std::uint64_t req_id{0};
    pike::OpId op{0};
    ModelRefreshCallback cb{};
    std::shared_ptr<bool> finished{std::make_shared<bool>(false)};
  };

  struct PendingProviderReload {
    std::uint64_t req_id{0};
    pike::OpId op{0};
    ProviderReloadCallback cb{};
    std::shared_ptr<bool> finished{std::make_shared<bool>(false)};
  };

  explicit UnixSocketSessionTransport(pike::EventLoop& loop_ref)
      : loop_(loop_ref) {}

  ~UnixSocketSessionTransport() override {
    lifetime_.Invalidate();
    CloseSocket(/*send_detach=*/false, /*unexpected_error=*/std::nullopt);
  }

  UnixSocketSessionTransport(const UnixSocketSessionTransport&) = delete;
  UnixSocketSessionTransport& operator=(const UnixSocketSessionTransport&) =
      delete;
  UnixSocketSessionTransport(UnixSocketSessionTransport&&) = delete;
  UnixSocketSessionTransport& operator=(UnixSocketSessionTransport&&) = delete;

  pike::Status ConnectAndAttach(std::string_view socket_path,
                                pike::session::SessionOpenSpec spec) {
    std::string resolved_sock{socket_path};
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
          "Unix socket path exceeds maximum sun_path length: " + resolved_sock);
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, resolved_sock.c_str(), resolved_sock.size() + 1);

    pike::UniqueFd raw_fd{
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!raw_fd) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        std::string{"failed to create AF_UNIX socket: "} +
                            std::strerror(errno));
    }

    if (::connect(raw_fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                  sizeof(addr)) != 0 &&
        errno != EINPROGRESS) {
      const int saved = errno;
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot connect to pike daemon at '" + resolved_sock +
                            "': " + std::strerror(saved));
    }

    fd_ = std::move(raw_fd);
    connected_ = true;
    attach_op_ = loop_.CreateOp();

    const auto self = lifetime_.Weak();
    const pike::Status reg =
        loop_.RegisterFd(fd_.Get(), EPOLLIN, [self](std::uint32_t ev) {
          if (auto* transport = self.Get(); transport != nullptr) {
            transport->OnSocketEvents(ev);
          }
        });
    if (!reg.has_value()) {
      (void)fd_.Close();
      connected_ = false;
      return reg;
    }

    if (spec.cwd.empty()) {
      spec.cwd = pike::config::ResolvePath(".");
    }
    SendLine(SerializeDaemonClientFrame(
        DaemonClientFrame{DaemonClientAttach{.spec = std::move(spec)}}));

    if (!attach_completed_) {
      const pike::Status st = loop_.RunUntil(
          attach_op_, pike::EventLoop::Now() + std::chrono::seconds{10});
      if (!st.has_value()) {
        return st;
      }
    }
    attach_op_ = 0;
    if (attach_error_.has_value()) {
      return std::unexpected(*attach_error_);
    }
    return pike::Ok();
  }

  pike::EventLoop& Loop() noexcept override { return loop_; }
  bool IsRemote() const noexcept override { return true; }
  bool IsConnected() const noexcept override { return connected_; }

  InitialState LoadInitialState() const override {
    InitialState init{};
    init.snapshot = initial_snapshot_;
    init.available_models = initial_models_;
    init.provider_statuses = initial_provider_statuses_;
    return init;
  }

  void Start(EventSink sink) override {
    sink_ = std::move(sink);
    started_ = true;
  }

  pike::Result<std::uint64_t> Submit(
      const pike::session::SessionCommand& command) override {
    if (!connected_ || !fd_) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "disconnected from pike daemon");
    }
    const std::uint64_t req_id = next_req_id_++;
    SendLine(SerializeDaemonClientFrame(DaemonClientFrame{
        DaemonClientCommand{.req_id = req_id, .command = command}}));
    return req_id;
  }

  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete) override {
    const pike::OpId op = loop_.CreateOp();
    if (!connected_ || !fd_) {
      if (on_complete) {
        on_complete(pike::Fail(pike::ErrorCode::kIoError,
                               "disconnected from pike daemon"));
      }
      loop_.Complete(op);
      return pike::AsyncOp{.op = op};
    }

    const std::uint64_t req_id = next_req_id_++;
    auto finished = std::make_shared<bool>(false);
    pending_refreshes_.push_back(PendingRefresh{
        .req_id = req_id,
        .op = op,
        .cb = std::move(on_complete),
        .finished = finished,
    });

    SendLine(SerializeDaemonClientFrame(
        DaemonClientFrame{DaemonClientRefreshModels{.req_id = req_id}}));

    const auto self = lifetime_.Weak();
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [self, req_id, op, finished]() {
              auto* transport = self.Get();
              if (transport == nullptr || *finished) {
                return;
              }
              *finished = true;
              auto it = std::find_if(transport->pending_refreshes_.begin(),
                                     transport->pending_refreshes_.end(),
                                     [req_id](const PendingRefresh& pr) {
                                       return pr.req_id == req_id;
                                     });
              if (it != transport->pending_refreshes_.end()) {
                auto cb = std::move(it->cb);
                transport->pending_refreshes_.erase(it);
                if (cb) {
                  cb(pike::Fail(pike::ErrorCode::kCancelled,
                                "model refresh cancelled"));
                }
              }
              transport->loop_.Complete(op);
            },
    };
  }

  pike::AsyncOp ReloadProviders(bool refresh_catalog,
                                ProviderReloadCallback on_complete) override {
    const pike::OpId op = loop_.CreateOp();
    if (!connected_ || !fd_) {
      if (on_complete) {
        on_complete(pike::Fail(pike::ErrorCode::kIoError,
                               "disconnected from pike daemon"));
      }
      loop_.Complete(op);
      return pike::AsyncOp{.op = op};
    }

    const std::uint64_t req_id = next_req_id_++;
    auto finished = std::make_shared<bool>(false);
    pending_provider_reloads_.push_back(PendingProviderReload{
        .req_id = req_id,
        .op = op,
        .cb = std::move(on_complete),
        .finished = finished,
    });

    SendLine(SerializeDaemonClientFrame(
        DaemonClientFrame{DaemonClientReloadProviders{
            .req_id = req_id,
            .refresh_catalog = refresh_catalog,
        }}));

    const auto self = lifetime_.Weak();
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [self, req_id, op, finished]() {
              auto* transport = self.Get();
              if (transport == nullptr || *finished) {
                return;
              }
              *finished = true;
              auto it =
                  std::find_if(transport->pending_provider_reloads_.begin(),
                               transport->pending_provider_reloads_.end(),
                               [req_id](const PendingProviderReload& pr) {
                                 return pr.req_id == req_id;
                               });
              if (it != transport->pending_provider_reloads_.end()) {
                auto cb = std::move(it->cb);
                transport->pending_provider_reloads_.erase(it);
                if (cb) {
                  cb(pike::Fail(pike::ErrorCode::kCancelled,
                                "provider reload cancelled"));
                }
              }
              transport->loop_.Complete(op);
            },
    };
  }

  void Disconnect() override {
    CloseSocket(/*send_detach=*/true, /*unexpected_error=*/std::nullopt);
  }

  std::vector<std::string> ActiveToolNames() const override {
    return active_tools_;
  }

 private:
  void UpdateEpollInterest() {
    if (!fd_) {
      return;
    }
    const bool want_write = !write_buf_.empty();
    if (want_write == write_armed_) {
      return;
    }
    write_armed_ = want_write;
    const std::uint32_t events =
        EPOLLIN | (want_write ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
    (void)loop_.ModifyFd(fd_.Get(), events);
  }

  void FlushWrites() {
    while (fd_.Valid() && !write_buf_.empty()) {
      const ssize_t n = ::send(fd_.Get(), write_buf_.data(), write_buf_.size(),
                               MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n > 0) {
        write_buf_.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        UpdateEpollInterest();
        return;
      }
      CloseSocket(
          /*send_detach=*/false,
          pike::MakeError(pike::ErrorCode::kIoError,
                          std::string{"connection to pike daemon lost: "} +
                              std::strerror(errno)));
      return;
    }
    UpdateEpollInterest();
  }

  void SendLine(std::string line) {
    if (!fd_) {
      return;
    }
    line.push_back('\n');
    write_buf_ += line;
    FlushWrites();
  }

  void FailPendingRefreshes(const pike::Error& err) {
    std::vector<PendingRefresh> drained = std::move(pending_refreshes_);
    pending_refreshes_.clear();
    for (PendingRefresh& pr : drained) {
      if (pr.finished && !*pr.finished) {
        *pr.finished = true;
        if (pr.cb) {
          pr.cb(std::unexpected(err));
        }
        if (pr.op != 0) {
          loop_.Complete(pr.op);
        }
      }
    }
    std::vector<PendingProviderReload> drained_reloads =
        std::move(pending_provider_reloads_);
    pending_provider_reloads_.clear();
    for (PendingProviderReload& pr : drained_reloads) {
      if (pr.finished && !*pr.finished) {
        *pr.finished = true;
        if (pr.cb) {
          pr.cb(std::unexpected(err));
        }
        if (pr.op != 0) {
          loop_.Complete(pr.op);
        }
      }
    }
  }

  void CloseSocket(bool send_detach,
                   std::optional<pike::Error> unexpected_error) {
    const bool was_attached = connected_ && attach_completed_;
    if (fd_.Valid()) {
      if (send_detach) {
        std::string msg =
            SerializeDaemonClientFrame(DaemonClientFrame{DaemonClientDetach{}});
        msg.push_back('\n');
        (void)::send(fd_.Get(), msg.data(), msg.size(),
                     MSG_NOSIGNAL | MSG_DONTWAIT);
      }
      pike::UniqueFd closing = std::move(fd_);
      connected_ = false;
      write_armed_ = false;
      write_buf_.clear();
      read_buf_.clear();
      (void)loop_.RemoveFd(closing.Get());
      (void)closing.Close();
    } else {
      connected_ = false;
    }

    if (!attach_completed_ && attach_op_ != 0) {
      attach_completed_ = true;
      if (!attach_error_.has_value()) {
        attach_error_ = unexpected_error.value_or(pike::MakeError(
            pike::ErrorCode::kIoError, "daemon closed socket during attach"));
      }
      loop_.Complete(attach_op_);
    }

    FailPendingRefreshes(unexpected_error.value_or(pike::MakeError(
        pike::ErrorCode::kIoError, "disconnected from pike daemon")));

    if (was_attached && unexpected_error.has_value() && lifetime_.Alive() &&
        sink_.on_error) {
      sink_.on_error(*unexpected_error, /*disconnected=*/true);
    }
  }

  void HandleAttachedFrame(const DaemonServerAttached& frame) {
    if (!frame.ok) {
      attach_error_ =
          pike::MakeError(DecodeRemoteErrorCode(frame.error_code),
                          frame.error_message.empty() ? "daemon attach failed"
                                                      : frame.error_message);
    } else {
      initial_snapshot_ = frame.snapshot;
      initial_models_ = frame.available_models;
      initial_provider_statuses_ = frame.provider_statuses;
      active_tools_ = frame.active_tools;
    }
    if (!attach_completed_ && attach_op_ != 0) {
      attach_completed_ = true;
      loop_.Complete(attach_op_);
    }
  }

  void HandleAckFrame(const DaemonServerAck& frame) {
    if (frame.active_tools.has_value()) {
      active_tools_ = *frame.active_tools;
    }
    if (!sink_.on_command_ack) {
      return;
    }
    if (frame.ok) {
      sink_.on_command_ack(frame.req_id, true, std::nullopt);
      return;
    }
    const std::string msg = frame.error_message.empty()
                                ? std::string{"remote command failed"}
                                : frame.error_message;
    sink_.on_command_ack(
        frame.req_id, false,
        pike::MakeError(DecodeRemoteErrorCode(frame.error_code), msg));
  }

  void HandleEventFrame(const DaemonServerEvent& frame) {
    if (frame.active_tools.has_value()) {
      active_tools_ = *frame.active_tools;
    }
    if (!started_) {
      // Events arriving in the same recv() burst as DaemonServerAttached
      // before SessionChannel calls Start() must be folded into
      // initial_snapshot_ so nothing is dropped across the handshake boundary.
      std::visit(
          [this](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::session::ReadModelBase>) {
              initial_snapshot_ = item;
            } else if constexpr (std::is_same_v<
                                     T, pike::session::ReadModelPatch>) {
              pike::session::ApplyReadModelPatchInPlace(initial_snapshot_,
                                                        item);
            } else {
              static_assert(false, "unhandled ReadModelEvent alternative");
            }
          },
          frame.event);
      return;
    }
    if (sink_.on_event) {
      sink_.on_event(frame.event);
    }
  }

  void HandleModelsRefreshedFrame(const DaemonServerModelsRefreshed& frame) {
    auto it = std::find_if(pending_refreshes_.begin(), pending_refreshes_.end(),
                           [id = frame.req_id](const PendingRefresh& pr) {
                             return pr.req_id == id;
                           });
    if (it == pending_refreshes_.end()) {
      if (frame.ok) {
        if (!started_) {
          initial_models_ = frame.available_models;
        } else if (sink_.on_models_updated) {
          sink_.on_models_updated(frame.available_models);
        }
      }
      return;
    }
    PendingRefresh pr = std::move(*it);
    pending_refreshes_.erase(it);
    if (!pr.finished || *pr.finished) {
      return;
    }
    *pr.finished = true;
    if (pr.cb) {
      if (frame.ok) {
        pr.cb(frame.available_models);
      } else {
        pr.cb(std::unexpected(pike::MakeError(
            DecodeRemoteErrorCode(frame.error_code),
            frame.error_message.empty() ? "remote model refresh failed"
                                        : frame.error_message)));
      }
    }
    if (pr.op != 0) {
      loop_.Complete(pr.op);
    }
  }

  void HandleProvidersReloadedFrame(
      const DaemonServerProvidersReloaded& frame) {
    auto it = std::find_if(
        pending_provider_reloads_.begin(), pending_provider_reloads_.end(),
        [id = frame.req_id](const PendingProviderReload& pr) {
          return pr.req_id == id;
        });
    if (it == pending_provider_reloads_.end()) {
      if (frame.ok) {
        if (!started_) {
          initial_models_ = frame.available_models;
          initial_provider_statuses_ = frame.provider_statuses;
        } else if (sink_.on_providers_reloaded) {
          sink_.on_providers_reloaded(frame.available_models,
                                      frame.provider_statuses);
        } else if (sink_.on_models_updated) {
          sink_.on_models_updated(frame.available_models);
        }
      }
      return;
    }
    PendingProviderReload pr = std::move(*it);
    pending_provider_reloads_.erase(it);
    if (!pr.finished || *pr.finished) {
      return;
    }
    *pr.finished = true;
    if (pr.cb) {
      if (frame.ok) {
        pr.cb(ProviderReloadResult{
            .available_models = frame.available_models,
            .provider_statuses = frame.provider_statuses,
        });
      } else {
        pr.cb(std::unexpected(pike::MakeError(
            DecodeRemoteErrorCode(frame.error_code),
            frame.error_message.empty() ? "remote provider reload failed"
                                        : frame.error_message)));
      }
    }
    if (pr.op != 0) {
      loop_.Complete(pr.op);
    }
  }

  void HandleLine(std::string_view line) {
    if (line.empty()) {
      return;
    }
    auto parsed = ParseDaemonServerFrame(line);
    if (!parsed.has_value()) {
      return;
    }
    std::visit(
        [this](const auto& frame) {
          using T = std::decay_t<decltype(frame)>;
          if constexpr (std::is_same_v<T, DaemonServerAttached>) {
            HandleAttachedFrame(frame);
          } else if constexpr (std::is_same_v<T, DaemonServerAck>) {
            HandleAckFrame(frame);
          } else if constexpr (std::is_same_v<T, DaemonServerEvent>) {
            HandleEventFrame(frame);
          } else if constexpr (std::is_same_v<T, DaemonServerModelsRefreshed>) {
            HandleModelsRefreshedFrame(frame);
          } else if constexpr (std::is_same_v<T,
                                              DaemonServerProvidersReloaded>) {
            HandleProvidersReloadedFrame(frame);
          } else {
            static_assert(false, "unhandled server frame");
          }
        },
        *parsed);
  }

  void OnSocketEvents(std::uint32_t events) {
    if ((events & EPOLLOUT) != 0U) {
      FlushWrites();
    }
    if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0U) {
      std::array<char, 16384> buf{};
      while (fd_.Valid()) {
        const ssize_t n =
            ::recv(fd_.Get(), buf.data(), buf.size(), MSG_DONTWAIT);
        if (n > 0) {
          read_buf_.append(buf.data(), static_cast<std::size_t>(n));
          std::size_t nl = 0;
          while (fd_.Valid() &&
                 (nl = read_buf_.find('\n')) != std::string::npos) {
            if (nl > kMaxDaemonFrameBytes) {
              CloseSocket(
                  /*send_detach=*/false,
                  pike::MakeError(pike::ErrorCode::kProtocolError,
                                  "daemon frame exceeded 32 MiB limit"));
              return;
            }
            std::string line = read_buf_.substr(0, nl);
            if (!line.empty() && line.back() == '\r') {
              line.pop_back();
            }
            read_buf_.erase(0, nl + 1);
            HandleLine(line);
            if (attach_error_.has_value()) {
              return;
            }
          }
          if (fd_.Valid() && read_buf_.size() > kMaxDaemonFrameBytes) {
            CloseSocket(
                /*send_detach=*/false,
                pike::MakeError(pike::ErrorCode::kProtocolError,
                                "daemon frame exceeded 32 MiB limit"));
            return;
          }
          continue;
        }
        if (n == 0) {
          CloseSocket(
              /*send_detach=*/false,
              pike::MakeError(pike::ErrorCode::kIoError,
                              "connection closed by pike daemon"));
          return;
        }
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        CloseSocket(
            /*send_detach=*/false,
            pike::MakeError(pike::ErrorCode::kIoError,
                            std::string{"daemon socket read failed: "} +
                                std::strerror(errno)));
        return;
      }
    }
  }

  pike::EventLoop& loop_;
  pike::UniqueFd fd_{};
  bool connected_{false};
  bool write_armed_{false};
  std::string read_buf_{};
  std::string write_buf_{};
  std::uint64_t next_req_id_{1};

  pike::session::ReadModelBase initial_snapshot_{};
  std::vector<pike::ai::ModelInfo> initial_models_{};
  std::vector<pike::ai::ProviderStatus> initial_provider_statuses_{};
  std::vector<std::string> active_tools_{};
  std::vector<PendingRefresh> pending_refreshes_{};
  std::vector<PendingProviderReload> pending_provider_reloads_{};

  bool attach_completed_{false};
  bool started_{false};
  pike::OpId attach_op_{0};
  std::optional<pike::Error> attach_error_{};
  EventSink sink_{};
  pike::LifetimeOwner<UnixSocketSessionTransport> lifetime_{this};
};

}  // namespace

pike::Result<std::unique_ptr<SessionChannel>> SessionChannel::ConnectUnixSocket(
    pike::EventLoop& loop, std::string_view socket_path,
    pike::session::SessionOpenSpec spec) {
  auto transport = std::make_unique<UnixSocketSessionTransport>(loop);
  PIKE_TRY(transport->ConnectAndAttach(socket_path, std::move(spec)));
  return SessionChannel::Create(std::move(transport));
}

}  // namespace pike::frontend
