#include "pike/frontend/SessionChannel.hpp"

#include "pike/ai/ModelResolver.hpp"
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
namespace {

pike::ErrorCode DecodeRemoteErrorCode(std::string_view raw) noexcept {
  if (raw.empty()) {
    return pike::ErrorCode::kInvalidArgument;
  }
  const pike::ErrorCode parsed = pike::ErrorCodeFromName(raw);
  return parsed == pike::ErrorCode::kUnknown ? pike::ErrorCode::kInvalidArgument
                                             : parsed;
}

bool MatchesAvailableRemoteModel(
    const pike::ai::ModelInfo& scoped,
    const std::vector<pike::ai::ModelInfo>& available_models) {
  for (const pike::ai::ModelInfo& avail : available_models) {
    if (avail.id == scoped.id &&
        (scoped.provider.empty() || avail.provider.empty() ||
         avail.provider == scoped.provider)) {
      return true;
    }
  }
  return false;
}

}  // namespace

struct UnixSocketSessionChannel::Impl {
  struct Subscriber {
    std::uint64_t id{0};
    EventCallback cb{};
  };

  struct ErrorSubscriber {
    std::uint64_t id{0};
    ErrorCallback cb{};
  };

  struct PendingRefresh {
    std::uint64_t req_id{0};
    pike::OpId op{0};
    ModelRefreshCallback cb{};
    std::shared_ptr<bool> finished{std::make_shared<bool>(false)};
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
  bool user_overrode_scoped_models{false};
  std::vector<std::string> active_tools{};
  std::vector<std::string> startup_diagnostics{};
  std::vector<Subscriber> subscribers{};
  std::vector<ErrorSubscriber> error_subscribers{};
  std::vector<PendingRefresh> pending_refreshes{};

  bool attach_completed{false};
  pike::OpId attach_op{0};
  std::optional<pike::Error> attach_error{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  explicit Impl(pike::EventLoop& loop_ref) : loop(loop_ref) {}

  ~Impl() {
    *alive = false;
    CloseSocket(/*send_detach=*/false, /*unexpected_error=*/std::nullopt);
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void UpdateEpollInterest() {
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
    if (fd < 0) {
      return;
    }
    line.push_back('\n');
    write_buf += line;
    FlushWrites();
  }

  void BroadcastError(const pike::Error& err, bool disconnected) {
    const std::vector<ErrorSubscriber> copy = error_subscribers;
    for (const ErrorSubscriber& sub : copy) {
      if (sub.cb) {
        sub.cb(err, disconnected);
      }
    }
  }

  void FailPendingRefreshes(const pike::Error& err) {
    std::vector<PendingRefresh> drained = std::move(pending_refreshes);
    pending_refreshes.clear();
    for (PendingRefresh& pr : drained) {
      if (pr.finished && !*pr.finished) {
        *pr.finished = true;
        if (pr.cb) {
          pr.cb(std::unexpected(err));
        }
        if (pr.op != 0) {
          loop.Complete(pr.op);
        }
      }
    }
  }

  void CloseSocket(bool send_detach,
                   std::optional<pike::Error> unexpected_error) {
    const bool was_attached = connected && attach_completed;
    if (fd >= 0) {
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
      read_buf.clear();
      (void)loop.RemoveFd(closing);
      (void)::close(closing);
    } else {
      connected = false;
    }

    if (!attach_completed && attach_op != 0) {
      attach_completed = true;
      if (!attach_error.has_value()) {
        attach_error = unexpected_error.value_or(pike::MakeError(
            pike::ErrorCode::kIoError, "daemon closed socket during attach"));
      }
      loop.Complete(attach_op);
    }

    FailPendingRefreshes(unexpected_error.value_or(pike::MakeError(
        pike::ErrorCode::kIoError, "disconnected from pike daemon")));

    if (was_attached && unexpected_error.has_value() && *alive) {
      base.last_error_code =
          std::string{pike::ErrorCodeName(unexpected_error->code)};
      base.last_error_message = unexpected_error->message;
      BroadcastError(*unexpected_error, /*disconnected=*/true);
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

  void ApplyAvailableModels(std::vector<pike::ai::ModelInfo> models) {
    available_models = std::move(models);
    model_ids.clear();
    model_ids.reserve(available_models.size());
    for (const pike::ai::ModelInfo& m : available_models) {
      model_ids.push_back(m.id);
    }
    if (!user_overrode_scoped_models) {
      const auto& enabled = base.resources.settings.enabled_models;
      if (!enabled.empty() && !available_models.empty()) {
        scoped_models = pike::ai::ResolveModelScope(enabled, available_models)
                            .scoped_models;
      } else if (enabled.empty()) {
        scoped_models.clear();
      }
    } else if (!available_models.empty()) {
      for (pike::ai::ScopedModel& sm : scoped_models) {
        for (const pike::ai::ModelInfo& avail : available_models) {
          if (avail.id == sm.model.id &&
              (sm.model.provider.empty() || avail.provider.empty() ||
               avail.provider == sm.model.provider)) {
            sm.model = avail;
            break;
          }
        }
      }
    }
  }

  void HandleAttachedFrame(const DaemonServerAttached& frame) {
    if (!frame.ok) {
      attach_error =
          pike::MakeError(DecodeRemoteErrorCode(frame.error_code),
                          frame.error_message.empty() ? "daemon attach failed"
                                                      : frame.error_message);
    } else {
      base = frame.snapshot;
      ApplyAvailableModels(frame.available_models);
      active_tools = frame.active_tools;
    }
    if (!attach_completed && attach_op != 0) {
      attach_completed = true;
      loop.Complete(attach_op);
    }
  }

  void HandleAckFrame(const DaemonServerAck& frame) {
    if (frame.active_tools.has_value()) {
      active_tools = *frame.active_tools;
    }
    if (frame.ok) {
      return;
    }
    const std::string msg = frame.error_message.empty()
                                ? std::string{"remote command failed"}
                                : frame.error_message;
    const pike::Error err =
        pike::MakeError(DecodeRemoteErrorCode(frame.error_code), msg);
    base.last_error_code = frame.error_code.empty()
                               ? std::string{pike::ErrorCodeName(err.code)}
                               : frame.error_code;
    base.last_error_message = err.message;
    BroadcastError(err, /*disconnected=*/false);
  }

  void HandleEventFrame(const DaemonServerEvent& frame) {
    if (frame.active_tools.has_value()) {
      active_tools = *frame.active_tools;
    }
    if (const auto* b =
            std::get_if<pike::session::ReadModelBase>(&frame.event)) {
      base = *b;
    } else if (const auto* p =
                   std::get_if<pike::session::ReadModelPatch>(&frame.event)) {
      pike::session::ApplyReadModelPatchInPlace(base, *p);
    }
    BroadcastEvent(frame.event);
  }

  void HandleModelsRefreshedFrame(const DaemonServerModelsRefreshed& frame) {
    if (frame.ok) {
      ApplyAvailableModels(frame.available_models);
    }
    auto it = std::find_if(pending_refreshes.begin(), pending_refreshes.end(),
                           [id = frame.req_id](const PendingRefresh& pr) {
                             return pr.req_id == id;
                           });
    if (it == pending_refreshes.end()) {
      return;
    }
    PendingRefresh pr = std::move(*it);
    pending_refreshes.erase(it);
    if (!pr.finished || *pr.finished) {
      return;
    }
    *pr.finished = true;
    if (pr.cb) {
      if (frame.ok) {
        pr.cb(available_models.size());
      } else {
        pr.cb(std::unexpected(pike::MakeError(
            DecodeRemoteErrorCode(frame.error_code),
            frame.error_message.empty() ? "remote model refresh failed"
                                        : frame.error_message)));
      }
    }
    if (pr.op != 0) {
      loop.Complete(pr.op);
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
          while (fd >= 0 && (nl = read_buf.find('\n')) != std::string::npos) {
            if (nl > kMaxDaemonFrameBytes) {
              CloseSocket(
                  /*send_detach=*/false,
                  pike::MakeError(pike::ErrorCode::kProtocolError,
                                  "daemon frame exceeded 32 MiB limit"));
              return;
            }
            std::string line = read_buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') {
              line.pop_back();
            }
            read_buf.erase(0, nl + 1);
            HandleLine(line);
          }
          if (fd >= 0 && read_buf.size() > kMaxDaemonFrameBytes) {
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

const pike::session::ReadModelBase& UnixSocketSessionChannel::Snapshot() const {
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

ChannelSubscription UnixSocketSessionChannel::SubscribeErrors(
    ErrorCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->error_subscribers.push_back(
      Impl::ErrorSubscriber{.id = id, .cb = std::move(callback)});
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return ChannelSubscription{[raw, alive_ref, id]() {
    if (!*alive_ref) {
      return;
    }
    raw->error_subscribers.erase(
        std::remove_if(
            raw->error_subscribers.begin(), raw->error_subscribers.end(),
            [id](const Impl::ErrorSubscriber& s) { return s.id == id; }),
        raw->error_subscribers.end());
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
  impl_->user_overrode_scoped_models = true;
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
  PIKE_TRY(Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}}));
  // Optimistically reflect model until the daemon's patch round-trips so
  // immediate sequential CycleModel() calls advance properly.
  impl_->base.model = std::string{model};
  return pike::Ok();
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
UnixSocketSessionChannel::CycleModel(bool backward) {
  const bool is_scoped = !impl_->scoped_models.empty();
  struct Candidate {
    pike::ai::ModelInfo model;
    std::optional<pike::ai::ThinkingLevel> thinking;
    bool has_capabilities{true};
  };
  std::vector<Candidate> list;
  if (is_scoped) {
    for (const pike::ai::ScopedModel& sm : impl_->scoped_models) {
      if (impl_->available_models.empty() ||
          MatchesAvailableRemoteModel(sm.model, impl_->available_models)) {
        list.push_back(
            Candidate{.model = sm.model,
                      .thinking = sm.thinking_level,
                      .has_capabilities = !impl_->available_models.empty() ||
                                          sm.model.SupportsReasoning()});
      }
    }
  } else if (!impl_->available_models.empty()) {
    for (const pike::ai::ModelInfo& m : impl_->available_models) {
      list.push_back(Candidate{
          .model = m, .thinking = std::nullopt, .has_capabilities = true});
    }
  } else {
    for (const std::string& id : impl_->model_ids) {
      list.push_back(Candidate{
          .model =
              pike::ai::ModelInfo{
                  .id = id, .name = id, .provider = impl_->base.provider},
          .thinking = std::nullopt,
          .has_capabilities = false,
      });
    }
  }

  if (list.empty()) {
    return std::optional<ModelCycleResult>{std::nullopt};
  }

  const std::string_view active_id = impl_->base.model;
  int current_index = -1;
  for (std::size_t i = 0; i < list.size(); ++i) {
    const pike::ai::ModelInfo& cm = list[i].model;
    if (cm.id == active_id ||
        (!cm.provider.empty() && (cm.provider + "/" + cm.id) == active_id)) {
      current_index = static_cast<int>(i);
      break;
    }
  }

  std::size_t next_index = 0;
  if (current_index == -1) {
    next_index = backward ? (list.size() - 1) : 0;
  } else if (list.size() == 1) {
    return std::optional<ModelCycleResult>{std::nullopt};
  } else if (backward) {
    next_index = (static_cast<std::size_t>(current_index) + list.size() - 1) %
                 list.size();
  } else {
    next_index = (static_cast<std::size_t>(current_index) + 1) % list.size();
  }

  const Candidate& chosen = list[next_index];
  const std::string model_key =
      chosen.model.provider.empty()
          ? chosen.model.id
          : (chosen.model.provider + "/" + chosen.model.id);
  PIKE_TRY(SwitchModel(model_key));

  const auto current_lvl =
      pike::ai::ParseThinkingLevel(impl_->base.thinking_level);
  pike::ai::ThinkingLevel effective_thinking =
      current_lvl.value_or(pike::ai::ThinkingLevel::kOff);

  if (chosen.thinking.has_value()) {
    const pike::ai::ThinkingLevel target =
        chosen.has_capabilities ? chosen.model.ClampThinking(*chosen.thinking)
                                : *chosen.thinking;
    PIKE_TRY(Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = target}}));
    impl_->base.thinking_level =
        std::string{pike::ai::ThinkingLevelName(target)};
    effective_thinking = target;
  } else if (chosen.has_capabilities && current_lvl.has_value()) {
    const pike::ai::ThinkingLevel clamped =
        chosen.model.ClampThinking(*current_lvl);
    if (clamped != *current_lvl) {
      PIKE_TRY(Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = clamped}}));
      impl_->base.thinking_level =
          std::string{pike::ai::ThinkingLevelName(clamped)};
    }
    effective_thinking = clamped;
  }

  return std::optional<ModelCycleResult>{ModelCycleResult{
      .model = chosen.model,
      .thinking_level = effective_thinking,
      .is_scoped = is_scoped,
  }};
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
UnixSocketSessionChannel::CycleThinkingLevel() {
  const auto model_info = CurrentModelInfo();
  if (model_info.has_value() && !model_info->SupportsReasoning()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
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
  impl_->base.thinking_level =
      std::string{pike::ai::ThinkingLevelName(levels[next])};
  return std::optional<pike::ai::ThinkingLevel>{levels[next]};
}

pike::AsyncOp UnixSocketSessionChannel::RefreshModels(
    ModelRefreshCallback on_complete) {
  const pike::OpId op = impl_->loop.CreateOp();
  if (!impl_->connected || impl_->fd < 0) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kIoError,
                             "disconnected from pike daemon"));
    }
    impl_->loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }

  const std::uint64_t req_id = impl_->next_req_id++;
  auto finished = std::make_shared<bool>(false);
  impl_->pending_refreshes.push_back(Impl::PendingRefresh{
      .req_id = req_id,
      .op = op,
      .cb = std::move(on_complete),
      .finished = finished,
  });

  impl_->SendLine(SerializeDaemonClientFrame(
      DaemonClientFrame{DaemonClientRefreshModels{.req_id = req_id}}));

  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [raw, alive_ref, req_id, op, finished]() {
            if (!*alive_ref || *finished) {
              return;
            }
            *finished = true;
            auto it = std::find_if(raw->pending_refreshes.begin(),
                                   raw->pending_refreshes.end(),
                                   [req_id](const Impl::PendingRefresh& pr) {
                                     return pr.req_id == req_id;
                                   });
            if (it != raw->pending_refreshes.end()) {
              auto cb = std::move(it->cb);
              raw->pending_refreshes.erase(it);
              if (cb) {
                cb(pike::Fail(pike::ErrorCode::kCancelled,
                              "model refresh cancelled"));
              }
            }
            raw->loop.Complete(op);
          },
  };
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
  impl_->CloseSocket(/*send_detach=*/true, /*unexpected_error=*/std::nullopt);
}

}  // namespace pike::frontend
