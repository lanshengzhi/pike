#include "pike/frontend/DaemonServer.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/AcpServer.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/file.h>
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

// Per-client outbound write-buffer backpressure threshold (16 MiB). When a slow
// native client stops reading and its `write_buf` reaches this high-water mark,
// `DaemonServer` pauses draining its `ReadModelSubscription` until `EPOLLOUT`
// flushes buffered bytes; `ReadModelSubscription` bounds queued patches and
// collapses any overflow into one fresh `ReadModelBase` snapshot.
constexpr std::size_t kNativeWriteHighWaterBytes =
    std::size_t{16} * 1024U * 1024U;
// Hard outbound buffer ceiling for ACP clients (which do not have snapshot
// overflow compaction).
constexpr std::size_t kMaxAcpWriteBufferBytes = std::size_t{32} * 1024U * 1024U;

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

  pike::UniqueFd probe_fd{
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!probe_fd) {
    return ProbeResult::kAbsentOrStale;
  }
  const int rc = ::connect(
      probe_fd.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  const int saved = errno;
  (void)probe_fd.Close();
  if (rc == 0 || saved == EAGAIN || saved == EINPROGRESS) {
    return ProbeResult::kLiveDaemon;
  }
  return ProbeResult::kAbsentOrStale;
}

pike::Result<pike::UniqueFd> AcquireExclusiveLockFile(
    const std::string& lock_path, std::string_view socket_path) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    pike::UniqueFd fd{
        ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)};
    if (!fd) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot open daemon lockfile '" + lock_path +
                            "': " + std::strerror(errno));
    }
    if (::flock(fd.Get(), LOCK_EX | LOCK_NB) != 0) {
      const int saved = errno;
      if (saved == EWOULDBLOCK || saved == EAGAIN) {
        return pike::Fail(pike::ErrorCode::kAlreadyExists,
                          "pike daemon is already listening on '" +
                              std::string{socket_path} + "'");
      }
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to lock daemon lockfile '" + lock_path +
                            "': " + std::strerror(saved));
    }
    struct stat st_fd{};
    struct stat st_path{};
    if (::fstat(fd.Get(), &st_fd) == 0 &&
        ::stat(lock_path.c_str(), &st_path) == 0 &&
        st_fd.st_dev == st_path.st_dev && st_fd.st_ino == st_path.st_ino) {
      return fd;
    }
    (void)::flock(fd.Get(), LOCK_UN);
  }
  return pike::Fail(pike::ErrorCode::kIoError,
                    "contested daemon lockfile '" + lock_path + "'");
}

bool EventMayMutateActiveTools(const pike::session::ReadModelEvent& ev) {
  if (std::holds_alternative<pike::session::ReadModelBase>(ev)) {
    return true;
  }
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
  if (patch == nullptr) {
    return false;
  }
  return std::visit(
      [](const auto& p) -> bool {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, pike::session::ResourcesReloaded> ||
                      std::is_same_v<T, pike::session::McpStateUpdated> ||
                      std::is_same_v<T, pike::session::SessionReplaced> ||
                      std::is_same_v<T, pike::session::BranchSwitched>) {
          return true;
        } else if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          return std::holds_alternative<
                     pike::session::RuntimeContextDeltaRecord>(p.record) ||
                 std::holds_alternative<pike::session::SessionGenesisRecord>(
                     p.record);
        } else if constexpr (
            std::is_same_v<T, pike::session::PromptAdmitted> ||
            std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
            std::is_same_v<T, pike::session::AssistantTextDelta> ||
            std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
            std::is_same_v<T, pike::session::ToolStarted> ||
            std::is_same_v<T, pike::session::ToolOutputDelta> ||
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::ToolCompleted> ||
            std::is_same_v<T, pike::session::UserBashOutputDelta> ||
            std::is_same_v<T, pike::session::InterruptRequested> ||
            std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::CompactionStarted> ||
            std::is_same_v<T, pike::session::CompactionFinished> ||
            std::is_same_v<T, pike::session::SessionSettingsChanged> ||
            std::is_same_v<T, pike::session::RunFinished> ||
            std::is_same_v<T, pike::session::SessionExported> ||
            std::is_same_v<T, pike::session::ApprovalRequested> ||
            std::is_same_v<T, pike::session::ApprovalResolved> ||
            std::is_same_v<T, pike::session::BackgroundProcessesUpdated> ||
            std::is_same_v<T, pike::session::SubagentStateChanged> ||
            std::is_same_v<T, pike::session::WorkspaceRestored> ||
            std::is_same_v<T, pike::session::SessionClosed>) {
          return false;
        } else {
          static_assert(false, "unhandled patch tool check");
        }
      },
      patch->payload);
}

pike::session::SessionReplaced BuildReplacedFromSnapshot(
    std::string reason, const pike::session::ReadModelBase& snap) {
  return pike::session::SessionReplaced{
      .reason = std::move(reason),
      .session_id = snap.session_id,
      .session_timestamp = snap.session_timestamp,
      .session_locator = snap.session_locator,
      .session_dir = snap.session_dir,
      .cwd = snap.cwd,
      .parent_session = snap.parent_session,
      .session_name = snap.session_name,
      .provider = snap.provider,
      .model = snap.model,
      .thinking_level = snap.thinking_level,
      .persisted = snap.persisted,
      .active_cursor = snap.active_cursor,
      .lineage = snap.lineage,
      .records = snap.records,
      .labels = snap.labels,
      .forked_editor_text = snap.forked_editor_text,
  };
}

}  // namespace

struct DaemonServer::Impl {
  enum class ClientProtocol : std::uint8_t {
    kUndetermined = 0,
    kAcp,
    kNativeChannel,
  };

  struct ClientConn {
    pike::UniqueFd fd{};
    bool write_armed{false};
    bool pumping_sub{false};
    // Set once the connection is doomed. `ClientConn` is never destroyed on
    // the stack of `SendToClient` / `FlushClient` (whose callers, including
    // `AcpServer::Impl` methods, still hold references); the reactor tears it
    // down on a 0ms `close_timer_id` via `CloseClient`.
    bool closing{false};
    pike::OpId close_timer_id{0};
    pike::OpId pump_timer_id{0};
    ClientProtocol protocol{ClientProtocol::kUndetermined};
    std::string read_buf{};
    std::string write_buf{};
    std::unique_ptr<AcpServer> acp{};
    pike::session::SessionCoordinator* coordinator{nullptr};
    pike::session::ReadModelSubscription sub{};
  };

  pike::session::WorkspaceEngine& engine;
  std::vector<pike::ai::ModelInfo> available_models;
  std::vector<pike::ai::ProviderStatus> provider_statuses;
  Config config;
  std::string socket_path{};
  std::string lock_path{};
  pike::UniqueFd lock_fd{};
  pike::UniqueFd listen_fd{};
  std::unordered_map<int, std::unique_ptr<ClientConn>> clients{};
  std::vector<pike::AsyncOp> active_refresh_ops{};
  pike::OpId idle_timer_id{0};
  bool stopped{false};
  pike::LifetimeOwner<Impl> lifetime{this};

  Impl(pike::session::WorkspaceEngine& eng,
       std::vector<pike::ai::ModelInfo> models, Config cfg,
       std::string resolved_socket, std::string resolved_lock,
       pike::UniqueFd acquired_lock_fd)
      : engine(eng),
        available_models(std::move(models)),
        provider_statuses(cfg.initial_provider_statuses),
        config(std::move(cfg)),
        socket_path(std::move(resolved_socket)),
        lock_path(std::move(resolved_lock)),
        lock_fd(std::move(acquired_lock_fd)) {}

  ~Impl() { Stop(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  pike::Result<pike::session::SessionCoordinator*> OpenSessionWithMcp(
      pike::session::SessionOpenSpec spec) {
    return engine.OpenSession(std::move(spec), std::nullopt, std::nullopt,
                              pike::session::WorkspaceEngine::McpOpenOptions{
                                  .discover_if_unconfigured = true,
                              });
  }

  std::vector<std::string> QueryActiveTools(
      const pike::session::SessionCoordinator* coord) const {
    if (coord == nullptr) {
      return {};
    }
    if (auto* pipe = engine.GetSessionPipeline(coord); pipe != nullptr) {
      return pipe->ActiveToolNames();
    }
    return {};
  }

  std::size_t CountClientsAttachedTo(
      const pike::session::SessionCoordinator* coord) const noexcept {
    if (coord == nullptr) {
      return 0;
    }
    std::size_t count = 0;
    for (const auto& [_, c] : clients) {
      if (!c->closing && c->coordinator == coord) {
        ++count;
      }
    }
    return count;
  }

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
    const auto weak = lifetime.Weak();
    idle_timer_id = engine.Loop().ScheduleTimerAfter(delay, [weak]() {
      Impl* self = weak.Get();
      if (self == nullptr || self->stopped) {
        return;
      }
      self->idle_timer_id = 0;
      if (!self->clients.empty()) {
        return;
      }
      if (self->engine.HasActiveRuns()) {
        self->ArmIdleTimerIfEligible();
        return;
      }
      auto cb = self->config.on_idle_shutdown;
      self->Stop();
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
    lifetime.Invalidate();
    CancelIdleTimer();

    for (pike::AsyncOp& op : active_refresh_ops) {
      op.Cancel();
    }
    active_refresh_ops.clear();

    std::vector<int> fds;
    fds.reserve(clients.size());
    for (const auto& [fd, _] : clients) {
      fds.push_back(fd);
    }
    for (const int fd : fds) {
      CloseClient(fd);
    }
    clients.clear();

    if (listen_fd.Valid()) {
      (void)engine.Loop().RemoveFd(listen_fd.Get());
      (void)listen_fd.Close();
    }
    if (!socket_path.empty()) {
      (void)::unlink(socket_path.c_str());
    }
    if (lock_fd.Valid()) {
      if (!lock_path.empty()) {
        (void)::unlink(lock_path.c_str());
      }
      (void)::flock(lock_fd.Get(), LOCK_UN);
      (void)lock_fd.Close();
    }
  }

  void UpdateClientInterest(ClientConn& conn) {
    if (!conn.fd || conn.closing) {
      return;
    }
    const bool want_write = !conn.write_buf.empty();
    if (want_write == conn.write_armed) {
      return;
    }
    conn.write_armed = want_write;
    const std::uint32_t ev =
        EPOLLIN | (want_write ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
    (void)engine.Loop().ModifyFd(conn.fd.Get(), ev);
  }

  void FlushClient(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.closing) {
      return;
    }
    while (!conn.write_buf.empty()) {
      const ssize_t n =
          ::send(conn.fd.Get(), conn.write_buf.data(), conn.write_buf.size(),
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
      ScheduleCloseClient(fd);
      return;
    }
    UpdateClientInterest(conn);
    if (conn.protocol == ClientProtocol::kNativeChannel && !conn.pumping_sub) {
      PumpNativeSubscription(fd);
    }
  }

  void SendToClient(int fd, std::string_view json_line) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.closing) {
      return;
    }
    if (conn.protocol == ClientProtocol::kAcp &&
        conn.write_buf.size() + json_line.size() + 1 >
            kMaxAcpWriteBufferBytes) {
      ScheduleCloseClient(fd);
      return;
    }
    conn.write_buf.append(json_line);
    conn.write_buf.push_back('\n');
    FlushClient(fd);
  }

  void PumpNativeSubscription(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.closing || conn.pumping_sub || conn.coordinator == nullptr) {
      return;
    }
    if (conn.write_buf.size() >= kNativeWriteHighWaterBytes) {
      UpdateClientInterest(conn);
      return;
    }
    if (conn.pump_timer_id != 0) {
      (void)engine.Loop().CancelTimer(conn.pump_timer_id);
      conn.pump_timer_id = 0;
    }
    conn.pumping_sub = true;
    std::vector<pike::session::ReadModelEvent> events = conn.sub.Drain();
    for (pike::session::ReadModelEvent& ev : events) {
      DaemonServerEvent wire_ev{.event = std::move(ev)};
      if (EventMayMutateActiveTools(wire_ev.event)) {
        wire_ev.active_tools = QueryActiveTools(conn.coordinator);
      }
      conn.write_buf.append(
          SerializeDaemonServerFrame(DaemonServerFrame{std::move(wire_ev)}));
      conn.write_buf.push_back('\n');
    }
    if (!events.empty()) {
      FlushClient(fd);
    }
    if (const auto after = clients.find(fd); after != clients.end()) {
      after->second->pumping_sub = false;
    }
  }

  void ScheduleNativePump(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.closing || conn.pump_timer_id != 0 ||
        conn.coordinator == nullptr ||
        conn.write_buf.size() >= kNativeWriteHighWaterBytes) {
      return;
    }
    const auto weak = lifetime.Weak();
    conn.pump_timer_id =
        engine.Loop().ScheduleTimer(pike::EventLoop::Now(), [weak, fd]() {
          Impl* self = weak.Get();
          if (self == nullptr || self->stopped) {
            return;
          }
          if (const auto cur = self->clients.find(fd);
              cur != self->clients.end()) {
            cur->second->pump_timer_id = 0;
            self->PumpNativeSubscription(fd);
          }
        });
  }

  void BindNativeClientSubscription(int fd, ClientConn& conn,
                                    pike::session::SessionCoordinator* coord) {
    if (conn.pump_timer_id != 0) {
      (void)engine.Loop().CancelTimer(conn.pump_timer_id);
      conn.pump_timer_id = 0;
    }
    conn.sub.Reset();
    if (conn.closing) {
      conn.coordinator = nullptr;
      return;
    }
    conn.coordinator = coord;
    if (coord == nullptr) {
      return;
    }
    const auto weak = lifetime.Weak();
    conn.sub = coord->Subscribe(
        256, [weak, fd](const pike::session::ReadModelEvent& ev) {
          Impl* self = weak.Get();
          if (self == nullptr) {
            return;
          }
          const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev);
          if (p == nullptr) {
            return;
          }
          if (std::holds_alternative<pike::session::RunFinished>(p->payload)) {
            self->ArmIdleTimerIfEligible();
          }
          // `ReadModelBroker::Notify` invokes `live` before appending `patch`
          // to `pending_patches`, so coalesce a 0ms reactor drain wakeup.
          self->ScheduleNativePump(fd);
        });
    // Discard the duplicate initial Base snapshot placed in the subscription
    // queue at registration time.
    (void)conn.sub.Drain();
  }

  // Marks `fd` closing and defers destruction of its `ClientConn` to a 0ms
  // reactor timer, so callers up the stack keep valid references.
  void ScheduleCloseClient(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    ClientConn& conn = *it->second;
    if (conn.closing) {
      return;
    }
    conn.closing = true;
    conn.write_buf.clear();
    if (conn.pump_timer_id != 0) {
      (void)engine.Loop().CancelTimer(conn.pump_timer_id);
      conn.pump_timer_id = 0;
    }
    (void)engine.Loop().RemoveFd(fd);
    const auto weak = lifetime.Weak();
    conn.close_timer_id =
        engine.Loop().ScheduleTimer(pike::EventLoop::Now(), [weak, fd]() {
          Impl* self = weak.Get();
          if (self == nullptr) {
            return;
          }
          if (const auto cur = self->clients.find(fd);
              cur != self->clients.end()) {
            cur->second->close_timer_id = 0;
          }
          self->CloseClient(fd);
        });
  }

  // Destroys `fd`'s `ClientConn`. Only call where no reference to the
  // connection (or its `AcpServer`) is live further up the stack.
  void CloseClient(int fd) {
    const auto it = clients.find(fd);
    if (it == clients.end()) {
      return;
    }
    // Unlink before teardown: `~AcpServer` emits "cancelled" responses that
    // re-enter `SendToClient(fd)`, which must find no connection.
    std::unique_ptr<ClientConn> owned = std::move(it->second);
    clients.erase(it);
    owned->closing = true;
    if (owned->close_timer_id != 0) {
      (void)engine.Loop().CancelTimer(owned->close_timer_id);
      owned->close_timer_id = 0;
    }
    if (owned->pump_timer_id != 0) {
      (void)engine.Loop().CancelTimer(owned->pump_timer_id);
      owned->pump_timer_id = 0;
    }
    owned->sub.Reset();
    (void)engine.Loop().RemoveFd(fd);
    (void)owned->fd.Close();
    owned->acp.reset();
    owned.reset();
    ArmIdleTimerIfEligible();
  }

  pike::Result<pike::session::SessionCoordinator*> OpenIsolatedSwitchTarget(
      ClientConn& conn, const pike::session::SessionCommand& command,
      std::string& out_reason) {
    const auto& old_snap = conn.coordinator->Snapshot();
    const std::string cwd = old_snap.cwd;
    const std::string session_dir = old_snap.session_dir;
    const std::string old_sid = old_snap.session_id;
    const std::string old_locator =
        old_snap.session_locator.empty() ? old_sid : old_snap.session_locator;

    if (const auto* ns = std::get_if<pike::session::NewSession>(&command)) {
      out_reason = "new";
      pike::session::SessionOpenSpec spec =
          pike::session::SessionOpenSpec::New(ns->name, session_dir);
      spec.session_id = ns->session_id;
      spec.parent_session_id = ns->parent_session;
      spec.cwd = cwd;
      return OpenSessionWithMcp(std::move(spec));
    }

    if (const auto* rs = std::get_if<pike::session::ResumeSession>(&command)) {
      out_reason = "resume";
      if (rs->session_path_or_id.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "session path or id must not be empty");
      }
      // The resumed session keeps its persisted cwd.
      pike::session::SessionOpenSpec spec =
          pike::session::SessionOpenSpec::Open(rs->session_path_or_id,
                                               session_dir);
      return OpenSessionWithMcp(std::move(spec));
    }

    const bool is_fork =
        std::holds_alternative<pike::session::ForkSession>(command);
    out_reason = is_fork ? "fork" : "clone";

    if (conn.coordinator->HasActiveWork()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot execute command while work is active");
    }

    if (old_snap.records.empty()) {
      if (const auto* fs_cmd =
              std::get_if<pike::session::ForkSession>(&command);
          fs_cmd != nullptr && !fs_cmd->entry_id.empty()) {
        return pike::Fail(
            pike::ErrorCode::kNotFound,
            "entry '" + fs_cmd->entry_id + "' not found for forking");
      }
      pike::session::SessionOpenSpec spec = pike::session::SessionOpenSpec::New(
          is_fork ? std::string{} : old_snap.session_name, session_dir);
      spec.parent_session_id = old_locator;
      spec.cwd = cwd;
      return OpenSessionWithMcp(std::move(spec));
    }

    // Open an independent coordinator loaded with `old_sid`'s history (setting
    // `fork_record_id` so WorkspaceEngine creates a distinct ManagedSession
    // rather than returning the co-attached coordinator), then execute
    // ForkSession / CloneSession on the isolated coordinator.
    const std::string anchor_id = !old_snap.active_cursor.empty()
                                      ? old_snap.active_cursor
                                      : old_snap.records.front().id;
    pike::session::SessionOpenSpec carrier_spec =
        pike::session::SessionOpenSpec::Open(old_sid, session_dir, anchor_id);
    carrier_spec.cwd = cwd;
    PIKE_ASSIGN_OR_RETURN(pike::session::SessionCoordinator * isolated,
                          OpenSessionWithMcp(std::move(carrier_spec)));
    if (old_snap.active_cursor.empty()) {
      (void)isolated->Submit(pike::session::SessionCommand{
          pike::session::SwitchBranch{.record_id = {}}});
    }
    const pike::Status st = isolated->Submit(command);
    if (!st.has_value()) {
      // `isolated` still carries `old_sid`; close it by identity so the
      // co-attached coordinator sharing that ID stays open.
      if (isolated != conn.coordinator) {
        (void)engine.CloseSession(isolated);
      }
      return std::unexpected(st.error());
    }
    return isolated;
  }

  void HandleNativeCommand(int fd, ClientConn& conn,
                           const DaemonClientCommand& frame) {
    if (conn.coordinator == nullptr) {
      SendToClient(fd,
                   SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                       .req_id = frame.req_id,
                       .ok = false,
                       .error_code = "InvalidArgument",
                       .error_message = "client has not attached to a session",
                   }}));
      return;
    }

    const bool always_rebind =
        std::holds_alternative<pike::session::NewSession>(frame.command) ||
        std::holds_alternative<pike::session::ResumeSession>(frame.command);
    const bool co_attached_rebind =
        (std::holds_alternative<pike::session::ForkSession>(frame.command) ||
         std::holds_alternative<pike::session::CloneSession>(frame.command)) &&
        CountClientsAttachedTo(conn.coordinator) > 1;

    if (always_rebind || co_attached_rebind) {
      std::string reason;
      auto target = OpenIsolatedSwitchTarget(conn, frame.command, reason);
      if (!target.has_value()) {
        SendToClient(
            fd, SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                    .req_id = frame.req_id,
                    .ok = false,
                    .error_code =
                        std::string{pike::ErrorCodeName(target.error().code)},
                    .error_message = target.error().message,
                }}));
        return;
      }

      BindNativeClientSubscription(fd, conn, *target);
      const auto& new_snap = (*target)->Snapshot();
      const std::vector<std::string> tools = QueryActiveTools(*target);

      SendToClient(fd,
                   SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                       .req_id = frame.req_id,
                       .ok = true,
                       .active_tools = tools,
                   }}));
      SendToClient(
          fd,
          SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerEvent{
              .event =
                  pike::session::ReadModelEvent{pike::session::ReadModelPatch{
                      .revision = new_snap.revision,
                      .payload = BuildReplacedFromSnapshot(std::move(reason),
                                                           new_snap),
                  }},
              .active_tools = tools,
          }}));
      SendToClient(
          fd, SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerEvent{
                  .event = pike::session::ReadModelEvent{new_snap},
                  .active_tools = tools,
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
              .error_code = std::string{pike::ErrorCodeName(st.error().code)},
              .error_message = st.error().message,
          }}));
      return;
    }
    SendToClient(fd,
                 SerializeDaemonServerFrame(DaemonServerFrame{DaemonServerAck{
                     .req_id = frame.req_id,
                     .ok = true,
                     .active_tools = QueryActiveTools(conn.coordinator),
                 }}));
  }

  void BroadcastToOtherNativeClients(int exclude_fd, const std::string& line) {
    std::vector<int> targets;
    targets.reserve(clients.size());
    for (const auto& [client_fd, conn] : clients) {
      if (client_fd != exclude_fd && !conn->closing &&
          conn->protocol == ClientProtocol::kNativeChannel) {
        targets.push_back(client_fd);
      }
    }
    for (const int target_fd : targets) {
      SendToClient(target_fd, line);
    }
  }

  void BroadcastModelsToOtherNativeClients(int exclude_fd) {
    const std::string line = SerializeDaemonServerFrame(
        DaemonServerFrame{DaemonServerModelsRefreshed{
            .req_id = 0,
            .ok = true,
            .available_models = available_models,
        }});
    BroadcastToOtherNativeClients(exclude_fd, line);
  }

  void BroadcastProvidersReloadedToOtherNativeClients(int exclude_fd) {
    const std::string line = SerializeDaemonServerFrame(
        DaemonServerFrame{DaemonServerProvidersReloaded{
            .req_id = 0,
            .ok = true,
            .available_models = available_models,
            .provider_statuses = provider_statuses,
        }});
    BroadcastToOtherNativeClients(exclude_fd, line);
  }

  void HandleNativeRefreshModels(int fd,
                                 const DaemonClientRefreshModels& frame) {
    if (!config.refresh_models) {
      std::vector<pike::ai::ModelInfo> next;
      for (const pike::ai::ModelInfo& m : engine.Adapter().CatalogModels()) {
        if (m.kind == pike::ai::ModelKind::kChat) {
          next.push_back(m);
        }
      }
      if (!next.empty()) {
        available_models = std::move(next);
      }
      SendToClient(fd, SerializeDaemonServerFrame(
                           DaemonServerFrame{DaemonServerModelsRefreshed{
                               .req_id = frame.req_id,
                               .ok = true,
                               .available_models = available_models,
                           }}));
      BroadcastModelsToOtherNativeClients(fd);
      return;
    }

    const auto weak = lifetime.Weak();
    const std::uint64_t req_id = frame.req_id;
    pike::AsyncOp op = config.refresh_models(
        [weak, fd, req_id](pike::Result<std::vector<pike::ai::ModelInfo>> res) {
          Impl* self = weak.Get();
          if (self == nullptr || self->stopped) {
            return;
          }
          if (!res.has_value()) {
            self->SendToClient(
                fd,
                SerializeDaemonServerFrame(
                    DaemonServerFrame{DaemonServerModelsRefreshed{
                        .req_id = req_id,
                        .ok = false,
                        .error_code =
                            std::string{pike::ErrorCodeName(res.error().code)},
                        .error_message = res.error().message,
                    }}));
            return;
          }
          self->available_models = std::move(*res);
          self->SendToClient(fd,
                             SerializeDaemonServerFrame(
                                 DaemonServerFrame{DaemonServerModelsRefreshed{
                                     .req_id = req_id,
                                     .ok = true,
                                     .available_models = self->available_models,
                                 }}));
          self->BroadcastModelsToOtherNativeClients(fd);
        });
    if (op.cancel) {
      active_refresh_ops.push_back(std::move(op));
    }
  }

  void HandleNativeReloadProviders(int fd,
                                   const DaemonClientReloadProviders& frame) {
    if (!config.reload_providers) {
      std::vector<pike::ai::ModelInfo> next;
      for (const pike::ai::ModelInfo& m : engine.Adapter().CatalogModels()) {
        if (m.kind == pike::ai::ModelKind::kChat) {
          next.push_back(m);
        }
      }
      available_models = std::move(next);
      SendToClient(fd, SerializeDaemonServerFrame(
                           DaemonServerFrame{DaemonServerProvidersReloaded{
                               .req_id = frame.req_id,
                               .ok = true,
                               .available_models = available_models,
                               .provider_statuses = provider_statuses,
                           }}));
      BroadcastProvidersReloadedToOtherNativeClients(fd);
      return;
    }

    const auto weak = lifetime.Weak();
    const std::uint64_t req_id = frame.req_id;
    pike::AsyncOp op = config.reload_providers(
        frame.refresh_catalog,
        [weak, fd, req_id](pike::Result<ProviderReloadResult> res) {
          Impl* self = weak.Get();
          if (self == nullptr || self->stopped) {
            return;
          }
          if (!res.has_value()) {
            self->SendToClient(
                fd,
                SerializeDaemonServerFrame(
                    DaemonServerFrame{DaemonServerProvidersReloaded{
                        .req_id = req_id,
                        .ok = false,
                        .error_code =
                            std::string{pike::ErrorCodeName(res.error().code)},
                        .error_message = res.error().message,
                    }}));
            return;
          }
          self->available_models = std::move(res->available_models);
          self->provider_statuses = std::move(res->provider_statuses);
          self->SendToClient(
              fd, SerializeDaemonServerFrame(
                      DaemonServerFrame{DaemonServerProvidersReloaded{
                          .req_id = req_id,
                          .ok = true,
                          .available_models = self->available_models,
                          .provider_statuses = self->provider_statuses,
                      }}));
          self->BroadcastProvidersReloadedToOtherNativeClients(fd);
        });
    if (op.cancel) {
      active_refresh_ops.push_back(std::move(op));
    }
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
            auto opened = OpenSessionWithMcp(frame.spec);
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
            pike::session::SessionCoordinator* coord = *opened;
            const auto& snap = coord->Snapshot();
            std::vector<std::string> tools = QueryActiveTools(coord);
            SendToClient(fd, SerializeDaemonServerFrame(
                                 DaemonServerFrame{DaemonServerAttached{
                                     .ok = true,
                                     .snapshot = snap,
                                     .available_models = available_models,
                                     .active_tools = std::move(tools),
                                     .provider_statuses = provider_statuses,
                                 }}));
            BindNativeClientSubscription(fd, conn, coord);
          } else if constexpr (std::is_same_v<T, DaemonClientCommand>) {
            HandleNativeCommand(fd, conn, frame);
          } else if constexpr (std::is_same_v<T, DaemonClientRefreshModels>) {
            HandleNativeRefreshModels(fd, frame);
          } else if constexpr (std::is_same_v<T, DaemonClientReloadProviders>) {
            HandleNativeReloadProviders(fd, frame);
          } else if constexpr (std::is_same_v<T, DaemonClientDetach>) {
            should_close = true;
          } else {
            static_assert(false, "unhandled client frame");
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
        const auto weak = lifetime.Weak();
        conn.acp = std::make_unique<AcpServer>(
            engine, available_models, [weak, fd](std::string_view out_line) {
              if (Impl* self = weak.Get()) {
                self->SendToClient(fd, out_line);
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
    if (const auto it = clients.find(fd);
        it == clients.end() || it->second->closing) {
      return;
    }
    if ((events & EPOLLOUT) != 0U) {
      FlushClient(fd);
    }
    if ((events & (EPOLLIN | EPOLLHUP | EPOLLERR)) != 0U) {
      std::array<char, 16384> buf{};
      while (clients.contains(fd)) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
        if (n > 0) {
          ClientConn& conn = *clients[fd];
          if (conn.closing) {
            return;
          }
          conn.read_buf.append(buf.data(), static_cast<std::size_t>(n));
          while (clients.contains(fd)) {
            ClientConn& cur = *clients[fd];
            if (cur.closing) {
              return;
            }
            const std::size_t nl = cur.read_buf.find('\n');
            if (nl == std::string::npos) {
              if (cur.read_buf.size() > kMaxDaemonFrameBytes) {
                CloseClient(fd);
                return;
              }
              break;
            }
            if (nl > kMaxDaemonFrameBytes) {
              CloseClient(fd);
              return;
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
    while (listen_fd.Valid()) {
      pike::UniqueFd client_fd{::accept4(listen_fd.Get(), nullptr, nullptr,
                                         SOCK_NONBLOCK | SOCK_CLOEXEC)};
      if (!client_fd) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      CancelIdleTimer();
      const int raw_client_fd = client_fd.Get();
      auto conn = std::make_unique<ClientConn>();
      conn->fd = std::move(client_fd);
      clients.emplace(raw_client_fd, std::move(conn));

      const auto weak = lifetime.Weak();
      if (!engine.Loop()
               .RegisterFd(raw_client_fd, EPOLLIN,
                           [weak, raw_client_fd](std::uint32_t ev) {
                             if (Impl* self = weak.Get()) {
                               self->OnClientEvents(raw_client_fd, ev);
                             }
                           })
               .has_value()) {
        clients.erase(raw_client_fd);
      }
    }
  }
};

DaemonServer::DaemonServer(PassKey, std::unique_ptr<Impl> impl) noexcept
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
    const bool created_parent = fs::create_directories(parent, ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot create daemon runtime directory '" +
                            parent.string() + "': " + ec.message());
    }
    if (created_parent && ::chmod(parent.c_str(), 0700) != 0) {
      const int saved = errno;
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot set 0700 permissions on daemon runtime "
                        "directory '" +
                            parent.string() + "': " + std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }
  }

  const std::string lock_path = resolved_sock + ".lock";
  PIKE_ASSIGN_OR_RETURN(pike::UniqueFd lock_fd,
                        AcquireExclusiveLockFile(lock_path, resolved_sock));
  auto release_lock = [&]() {
    if (lock_fd.Valid()) {
      (void)::unlink(lock_path.c_str());
      (void)::flock(lock_fd.Get(), LOCK_UN);
      (void)lock_fd.Close();
    }
  };

  if (ProbeExistingSocket(resolved_sock) == ProbeResult::kLiveDaemon) {
    release_lock();
    return pike::Fail(
        pike::ErrorCode::kAlreadyExists,
        "pike daemon is already listening on '" + resolved_sock + "'");
  }
  (void)::unlink(resolved_sock.c_str());

  pike::UniqueFd fd{
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!fd) {
    const int saved = errno;
    release_lock();
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"failed to create daemon socket: "} + std::strerror(saved));
  }

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, resolved_sock.c_str(), resolved_sock.size() + 1);

  const mode_t old_umask = ::umask(0077);
  const int bind_rc =
      ::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  const int bind_err = errno;
  (void)::umask(old_umask);

  if (bind_rc != 0) {
    (void)fd.Close();
    release_lock();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to bind daemon socket '" + resolved_sock +
                          "': " + std::strerror(bind_err));
  }
  if (::chmod(resolved_sock.c_str(), 0600) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(resolved_sock.c_str());
    release_lock();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot enforce 0600 permissions on daemon socket '" +
                          resolved_sock + "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  if (::listen(fd.Get(), 32) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(resolved_sock.c_str());
    release_lock();
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"failed to listen on daemon socket: "} +
                          std::strerror(saved));
  }

  auto impl = std::make_unique<Impl>(
      engine, std::move(available_models), std::move(config),
      std::move(resolved_sock), lock_path, std::move(lock_fd));
  const int raw_listen_fd = fd.Get();
  impl->listen_fd = std::move(fd);
  const auto weak = impl->lifetime.Weak();

  const pike::Status reg =
      engine.Loop().RegisterFd(raw_listen_fd, EPOLLIN, [weak](std::uint32_t) {
        if (Impl* self = weak.Get()) {
          self->AcceptPendingClients();
        }
      });
  if (!reg.has_value()) {
    impl->Stop();
    return std::unexpected(reg.error());
  }

  impl->ArmIdleTimerIfEligible();
  return std::make_unique<DaemonServer>(PassKey{}, std::move(impl));
}

pike::Result<std::unique_ptr<DaemonServer>> DaemonServer::Start(
    FrontendRuntime& runtime, Config config) {
  if (config.initial_provider_statuses.empty()) {
    config.initial_provider_statuses = runtime.ProviderStatuses();
  }
  if (!config.refresh_models) {
    config.refresh_models = [&runtime](auto done) -> pike::AsyncOp {
      return runtime.RefreshModels([&runtime, done = std::move(done)](
                                       pike::Result<std::size_t> res) mutable {
        if (!res.has_value()) {
          done(std::unexpected(std::move(res.error())));
          return;
        }
        done(runtime.AvailableModels());
      });
    };
  }
  if (!config.reload_providers) {
    config.reload_providers = [&runtime](bool refresh_catalog,
                                         auto done) -> pike::AsyncOp {
      const pike::Status st = runtime.ReloadProviders();
      if (!st.has_value()) {
        if (done) {
          done(std::unexpected(st.error()));
        }
        return {};
      }
      if (!refresh_catalog) {
        if (done) {
          done(ProviderReloadResult{
              .available_models = runtime.AvailableModels(),
              .provider_statuses = runtime.ProviderStatuses(),
          });
        }
        return {};
      }
      return runtime.RefreshModels([&runtime, done = std::move(done)](
                                       pike::Result<std::size_t> res) mutable {
        if (!res.has_value()) {
          done(std::unexpected(std::move(res.error())));
          return;
        }
        done(ProviderReloadResult{
            .available_models = runtime.AvailableModels(),
            .provider_statuses = runtime.ProviderStatuses(),
        });
      });
    };
  }
  return Start(runtime.Engine(), runtime.AvailableModels(), std::move(config));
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

  auto server = DaemonServer::Start(runtime, std::move(config));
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
  pike::UniqueFd sig_fd{};
  const bool mask_set = (::sigprocmask(SIG_BLOCK, &mask, &prev_mask) == 0);
  if (mask_set) {
    sig_fd.Reset(::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));
    if (sig_fd.Valid()) {
      const int raw_sig_fd = sig_fd.Get();
      (void)loop.RegisterFd(
          raw_sig_fd, EPOLLIN, [raw_sig_fd, &finish](std::uint32_t) {
            signalfd_siginfo info{};
            while (::read(raw_sig_fd, &info, sizeof(info)) > 0) {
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
  if (sig_fd.Valid()) {
    (void)loop.RemoveFd(sig_fd.Get());
    (void)sig_fd.Close();
  }
  if (mask_set) {
    (void)::sigprocmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  return 0;
}

}  // namespace pike::frontend
