#include "pike/frontend/SessionChannel.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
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

struct UnixSocketSessionChannel::Impl {
  struct Subscriber {
    std::uint64_t id{0};
    EventCallback cb{};
  };

  pike::EventLoop& loop;
  int fd{-1};
  bool connected{false};
  bool write_armed{false};
  std::string read_buf{};
  std::string write_buf{};
  std::uint64_t next_req_id{1};
  std::uint64_t next_sub_id{1};

  pike::session::ReadModelBase base{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<std::string> model_ids{};
  std::vector<pike::ai::ScopedModel> scoped_models{};
  std::vector<std::string> active_tools{};
  std::vector<std::string> startup_diagnostics{};
  std::vector<Subscriber> subscribers{};

  bool attach_completed{false};
  pike::OpId attach_op{0};
  std::optional<pike::Error> attach_error{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  explicit Impl(pike::EventLoop& loop_ref) : loop(loop_ref) {}

  ~Impl() {
    *alive = false;
    CloseSocket(/*send_detach=*/false);
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void UpdateepollInterest() {
    if (fd < 0) {
      return;
    }
    const bool want_write = !write_buf.empty();
    if (want_write == write_armed) {
      return;
    }
    write_armed = want_write;
    const std::uint32_t events =
        EPOLLIN | (want_write ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
    (void)loop.ModifyFd(fd, events);
  }

  void FlushWrites() {
    while (fd >= 0 && !write_buf.empty()) {
      const ssize_t n = ::send(fd, write_buf.data(), write_buf.size(),
                               MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n > 0) {
        write_buf.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        UpdateepollInterest();
        return;
      }
      CloseSocket(/*send_detach=*/false);
      return;
    }
    UpdateepollInterest();
  }

  void SendLine(std::string line) {
    if (fd < 0) {
      return;
    }
    line.push_back('\n');
    write_buf += line;
    FlushWrites();
  }

  void CloseSocket(bool send_detach) {
    if (fd < 0) {
      connected = false;
      return;
    }
    if (send_detach) {
      std::string msg =
          SerializeDaemonClientFrame(DaemonClientFrame{DaemonClientDetach{}});
      msg.push_back('\n');
      (void)::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    }
    const int closing = fd;
    fd = -1;
    connected = false;
    write_armed = false;
    write_buf.clear();
    (void)loop.RemoveFd(closing);
    (void)::close(closing);
    if (!attach_completed && attach_op != 0) {
      attach_completed = true;
      if (!attach_error.has_value()) {
        attach_error = pike::MakeError(pike::ErrorCode::kIoError,
                                       "daemon closed socket during attach");
      }
      loop.Complete(attach_op);
    }
  }

  void BroadcastEvent(const pike::session::ReadModelEvent& ev) {
    const std::vector<Subscriber> copy = subscribers;
    for (const Subscriber& sub : copy) {
      if (sub.cb) {
        sub.cb(ev);
      }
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
            if (!frame.ok) {
              attach_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                             frame.error_message.empty()
                                                 ? "daemon attach failed"
                                                 : frame.error_message);
            } else {
              base = frame.snapshot;
              available_models = frame.available_models;
              model_ids.clear();
              for (const pike::ai::ModelInfo& m : available_models) {
                model_ids.push_back(m.id);
              }
              active_tools = frame.active_tools;
            }
            if (!attach_completed && attach_op != 0) {
              attach_completed = true;
              loop.Complete(attach_op);
            }
          } else if constexpr (std::is_same_v<T, DaemonServerAck>) {
            if (!frame.ok && !frame.error_message.empty()) {
              base.last_error_code = frame.error_code;
              base.last_error_message = frame.error_message;
            }
          } else if constexpr (std::is_same_v<T, DaemonServerEvent>) {
            if (const auto* b =
                    std::get_if<pike::session::ReadModelBase>(&frame.event)) {
              base = *b;
            } else if (const auto* p =
                           std::get_if<pike::session::ReadModelPatch>(
                               &frame.event)) {
              pike::session::ApplyReadModelPatchInPlace(base, *p);
            }
            BroadcastEvent(frame.event);
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled server frame");
          }
        },
        *parsed);
  }

  void OnSocketEvents(std::uint32_t events) {
    if ((events & EPOLLOUT) != 0U) {
      FlushWrites();
    }
    if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0U) {
      char buf[16384];
      while (fd >= 0) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
          read_buf.append(buf, static_cast<std::size_t>(n));
          std::size_t nl = 0;
          while ((nl = read_buf.find('\n')) != std::string::npos) {
            std::string line = read_buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') {
              line.pop_back();
            }
            read_buf.erase(0, nl + 1);
            HandleLine(line);
          }
          continue;
        }
        if (n == 0) {
          CloseSocket(/*send_detach=*/false);
          return;
        }
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        CloseSocket(/*send_detach=*/false);
        return;
      }
    }
  }
};

UnixSocketSessionChannel::UnixSocketSessionChannel(
    std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

UnixSocketSessionChannel::~UnixSocketSessionChannel() = default;

pike::Result<std::unique_ptr<UnixSocketSessionChannel>>
UnixSocketSessionChannel::Connect(pike::EventLoop& loop,
                                  std::string_view socket_path,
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

  const int fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"failed to create AF_UNIX socket: "} +
                          std::strerror(errno));
  }

  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) !=
          0 &&
      errno != EINPROGRESS) {
    const int saved = errno;
    (void)::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot connect to pike daemon at '" + resolved_sock +
                          "': " + std::strerror(saved));
  }

  auto impl = std::make_unique<Impl>(loop);
  impl->fd = fd;
  impl->connected = true;
  impl->attach_op = loop.CreateOp();

  Impl* raw = impl.get();
  const std::shared_ptr<bool> alive_ref = impl->alive;
  const pike::Status reg =
      loop.RegisterFd(fd, EPOLLIN, [raw, alive_ref](std::uint32_t ev) {
        if (*alive_ref) {
          raw->OnSocketEvents(ev);
        }
      });
  if (!reg.has_value()) {
    impl->fd = -1;
    (void)::close(fd);
    return std::unexpected(reg.error());
  }

  if (spec.cwd.empty()) {
    spec.cwd = pike::config::ResolvePath(".");
  }
  impl->SendLine(SerializeDaemonClientFrame(
      DaemonClientFrame{DaemonClientAttach{.spec = std::move(spec)}}));

  if (!impl->attach_completed) {
    const pike::Status st = loop.RunUntil(
        impl->attach_op, pike::EventLoop::Now() + std::chrono::seconds{10});
    if (!st.has_value()) {
      return std::unexpected(st.error());
    }
  }
  impl->attach_op = 0;
  if (impl->attach_error.has_value()) {
    return std::unexpected(*impl->attach_error);
  }

  return std::unique_ptr<UnixSocketSessionChannel>{
      new UnixSocketSessionChannel(std::move(impl))};
}

pike::EventLoop& UnixSocketSessionChannel::Loop() noexcept {
  return impl_->loop;
}

bool UnixSocketSessionChannel::IsRemote() const noexcept { return true; }

bool UnixSocketSessionChannel::IsConnected() const noexcept {
  return impl_->connected;
}

pike::session::ReadModelBase UnixSocketSessionChannel::Snapshot() const {
  return impl_->base;
}

pike::Result<void> UnixSocketSessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  if (!impl_->connected || impl_->fd < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "disconnected from pike daemon");
  }
  impl_->SendLine(
      SerializeDaemonClientFrame(DaemonClientFrame{DaemonClientCommand{
          .req_id = impl_->next_req_id++, .command = command}}));
  return pike::Ok();
}

ChannelSubscription UnixSocketSessionChannel::Subscribe(
    EventCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->subscribers.push_back(
      Impl::Subscriber{.id = id, .cb = std::move(callback)});
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return ChannelSubscription{[raw, alive_ref, id]() {
    if (!*alive_ref) {
      return;
    }
    raw->subscribers.erase(
        std::remove_if(raw->subscribers.begin(), raw->subscribers.end(),
                       [id](const Impl::Subscriber& s) { return s.id == id; }),
        raw->subscribers.end());
  }};
}

const std::vector<pike::ai::ModelInfo>&
UnixSocketSessionChannel::AvailableModels() const noexcept {
  return impl_->available_models;
}

const std::vector<std::string>& UnixSocketSessionChannel::ModelIds()
    const noexcept {
  return impl_->model_ids;
}

const std::vector<pike::ai::ScopedModel>&
UnixSocketSessionChannel::ScopedModels() const noexcept {
  return impl_->scoped_models;
}

void UnixSocketSessionChannel::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  impl_->scoped_models = std::move(scoped);
}

std::optional<pike::ai::ModelInfo> UnixSocketSessionChannel::CurrentModelInfo()
    const {
  for (const pike::ai::ModelInfo& m : impl_->available_models) {
    if (m.id == impl_->base.model ||
        (!m.provider.empty() &&
         (m.provider + "/" + m.id) == impl_->base.model)) {
      return m;
    }
  }
  return std::nullopt;
}

std::vector<pike::ai::ThinkingLevel>
UnixSocketSessionChannel::AvailableThinkingLevels() const {
  return pike::ai::AvailableThinkingLevels(CurrentModelInfo());
}

pike::Result<void> UnixSocketSessionChannel::SwitchModel(
    std::string_view model) {
  return Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}});
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
UnixSocketSessionChannel::CycleModel(bool backward) {
  if (impl_->available_models.size() <= 1) {
    return std::optional<ModelCycleResult>{std::nullopt};
  }
  int cur = -1;
  for (std::size_t i = 0; i < impl_->available_models.size(); ++i) {
    const auto& m = impl_->available_models[i];
    if (m.id == impl_->base.model ||
        (!m.provider.empty() &&
         (m.provider + "/" + m.id) == impl_->base.model)) {
      cur = static_cast<int>(i);
      break;
    }
  }
  const std::size_t n = impl_->available_models.size();
  const std::size_t next =
      cur < 0 ? 0
              : (backward ? (static_cast<std::size_t>(cur) + n - 1) % n
                          : (static_cast<std::size_t>(cur) + 1) % n);
  const pike::ai::ModelInfo& chosen = impl_->available_models[next];
  const std::string model_key =
      chosen.provider.empty() ? chosen.id : (chosen.provider + "/" + chosen.id);
  PIKE_TRY(SwitchModel(model_key));
  const auto lvl = pike::ai::ParseThinkingLevel(impl_->base.thinking_level)
                       .value_or(pike::ai::ThinkingLevel::kOff);
  return std::optional<ModelCycleResult>{ModelCycleResult{
      .model = chosen,
      .thinking_level = chosen.ClampThinking(lvl),
      .is_scoped = !impl_->scoped_models.empty(),
  }};
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
UnixSocketSessionChannel::CycleThinkingLevel() {
  const auto levels = AvailableThinkingLevels();
  if (levels.size() <= 1) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  const auto cur = pike::ai::ParseThinkingLevel(impl_->base.thinking_level)
                       .value_or(pike::ai::ThinkingLevel::kOff);
  std::size_t next = 0;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    if (levels[i] == cur) {
      next = (i + 1) % levels.size();
      break;
    }
  }
  PIKE_TRY(Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = levels[next]}}));
  return std::optional<pike::ai::ThinkingLevel>{levels[next]};
}

pike::AsyncOp UnixSocketSessionChannel::RefreshModels(
    ModelRefreshCallback on_complete) {
  const pike::OpId op = impl_->loop.CreateOp();
  if (on_complete) {
    on_complete(impl_->available_models.size());
  }
  impl_->loop.Complete(op);
  return pike::AsyncOp{.op = op};
}

std::string_view UnixSocketSessionChannel::ActiveModel() const noexcept {
  return impl_->base.model;
}

std::string_view UnixSocketSessionChannel::ProviderName() const noexcept {
  return impl_->base.provider;
}

std::string_view UnixSocketSessionChannel::WorkspaceRoot() const noexcept {
  return impl_->base.cwd;
}

std::string_view UnixSocketSessionChannel::SessionDir() const noexcept {
  return impl_->base.session_dir;
}

std::vector<std::string> UnixSocketSessionChannel::ActiveToolNames() const {
  return impl_->active_tools;
}

const std::vector<std::string>& UnixSocketSessionChannel::StartupDiagnostics()
    const noexcept {
  return impl_->startup_diagnostics;
}

bool UnixSocketSessionChannel::McpStartupPending() const noexcept {
  return false;
}

void UnixSocketSessionChannel::Disconnect() {
  impl_->CloseSocket(/*send_detach=*/true);
}

}  // namespace pike::frontend
