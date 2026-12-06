#include "pike/cli/DaemonCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::cli {
namespace daemon_detail {

constexpr std::size_t kMaxDaemonFrameBytes = std::size_t{16} * 1024U * 1024U;
constexpr std::size_t kSocketReadChunkBytes = 16384U;
constexpr int kListenBacklog = 64;

struct DaemonRequestWire {
  std::optional<std::string> id{};
  std::string type{};
  std::string key{};
  std::string cwd{};
  std::string model{};
  std::string prompt{};
  bool in_memory{true};
  bool force{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = DaemonRequestWire;
    return std::tuple{
        Field("id", &T::id),
        Field("type", &T::type),
        Field("key", &T::key),
        Field("cwd", &T::cwd),
        Field("model", &T::model),
        Field("prompt", &T::prompt),
        Field("in_memory", &T::in_memory),
        Field("force", &T::force),
    };
  }
};

constexpr pike::json::DecodePolicy kDaemonDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

void AddUsage(pike::ai::TokenUsage& total, const pike::ai::TokenUsage& turn) {
  total.input += turn.input;
  total.output += turn.output;
  total.cache_read += turn.cache_read;
  total.cache_write += turn.cache_write;
  total.total_tokens += turn.total_tokens;
  if (turn.cache_write_1h) {
    total.cache_write_1h =
        total.cache_write_1h.value_or(0) + *turn.cache_write_1h;
  }
  if (turn.reasoning) {
    total.reasoning = total.reasoning.value_or(0) + *turn.reasoning;
  }
}

pike::Result<sockaddr_un> MakeUnixAddr(std::string_view path) {
  if (path.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "daemon socket path must not be empty");
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "daemon socket path exceeds Unix domain socket limit (" +
                          std::to_string(sizeof(addr.sun_path) - 1U) +
                          " bytes)");
  }
  std::memcpy(addr.sun_path, path.data(), path.size());
  addr.sun_path[path.size()] = '\0';
  return addr;
}

bool IsSocketAcceptingConnections(const sockaddr_un& addr) noexcept {
  pike::UniqueFd probe{::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  if (!probe.Valid()) {
    return false;
  }
  const int rc = ::connect(
      probe.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  return rc == 0 || errno == EINPROGRESS;
}

pike::Status EnsureParentDirectory(std::string_view socket_path) {
  std::error_code ec;
  const std::filesystem::path parent =
      std::filesystem::path{socket_path}.parent_path();
  if (parent.empty()) {
    return pike::Ok();
  }
  (void)std::filesystem::create_directories(parent, ec);
  if (ec) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create daemon socket directory '" +
                          parent.string() + "': " + ec.message());
  }
  if (::chmod(parent.c_str(), 0700) != 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "chmod('" + parent.string() + "') failed: " + std::strerror(errno));
  }
  return pike::Ok();
}

std::string MakeErrorResponse(const std::optional<std::string>& id,
                              std::string_view command,
                              std::string_view error) {
  pike::json::Writer w;
  w.BeginObject();
  if (id.has_value()) w.Field("id", *id);
  w.Field("type", "response");
  w.Field("command", command);
  w.Field("success", false);
  w.Field("error", error);
  w.EndObject();
  return w.Finish();
}

std::string MakeOkResponse(const std::optional<std::string>& id,
                           std::string_view command,
                           const std::function<void(pike::json::Writer&)>& fn) {
  pike::json::Writer w;
  w.BeginObject();
  if (id.has_value()) w.Field("id", *id);
  w.Field("type", "response");
  w.Field("command", command);
  w.Field("success", true);
  if (fn) {
    w.BeginObject("data");
    fn(w);
    w.EndObject();
  }
  w.EndObject();
  return w.Finish();
}

pike::Result<pike::UniqueFd> ConnectUnixSocket(
    pike::EventLoop& loop, std::string_view socket_path,
    pike::EventLoop::Deadline deadline) {
  PIKE_ASSIGN_OR_RETURN(const sockaddr_un addr, MakeUnixAddr(socket_path));
  pike::UniqueFd fd{
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!fd.Valid()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"socket() failed: "} + std::strerror(errno));
  }
  const int rc = ::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                           sizeof(addr));
  if (rc != 0) {
    if (errno != EINPROGRESS) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to connect to pike daemon at '" +
                            std::string{socket_path} +
                            "': " + std::strerror(errno));
    }
    const pike::OpId op = loop.CreateOp();
    PIKE_TRY(loop.RegisterFd(
        fd.Get(), EPOLLOUT, [&loop, op](std::uint32_t) { loop.Complete(op); }));
    const pike::Status wait = loop.RunUntil(op, deadline);
    (void)loop.RemoveFd(fd.Get());
    if (!wait.has_value()) {
      return pike::Fail(pike::ErrorCode::kTimeout,
                        "timed out connecting to pike daemon");
    }
    int so_err = 0;
    socklen_t len = sizeof(so_err);
    if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 ||
        so_err != 0) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "daemon socket connect error: " +
              std::string{std::strerror(so_err != 0 ? so_err : errno)});
    }
  }
  return fd;
}

}  // namespace daemon_detail

std::string ResolveDefaultDaemonSocketPath() {
  if (const char* env_sock = std::getenv("PIKE_DAEMON_SOCKET");
      env_sock != nullptr && *env_sock != '\0') {
    return std::string{env_sock};
  }
  if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR");
      xdg_rt != nullptr && *xdg_rt != '\0') {
    return (std::filesystem::path{xdg_rt} / "pike" / "daemon.sock").string();
  }
  const auto state_dir = pike::config::DefaultStateDir();
  const std::string base = state_dir.has_value() ? *state_dir : "/tmp";
  return (std::filesystem::path{base} / "daemon.sock").string();
}

struct DaemonServer::Impl {
  struct PendingRun {
    std::uint64_t client_id{0};
    std::optional<std::string> request_id{};
    std::string session_key{};
    bool close_after_run{false};
    std::uint64_t turns{0};
    pike::ai::TokenUsage usage{};
    std::string text{};
  };

  struct ResidentSession {
    std::string key{};
    std::string cwd{};
    std::string model{};
    std::unique_ptr<pike::frontend::SessionChannel> channel{};
    pike::session::ReadModelSubscription subscription{};
    std::optional<PendingRun> active_run{};
  };

  struct ClientConn {
    std::uint64_t id{0};
    pike::UniqueFd fd{};
    pike::PipeFramer framer{pike::PipeFramerLimits{
        .max_inbound_line_bytes = daemon_detail::kMaxDaemonFrameBytes,
        .max_outbound_bytes = daemon_detail::kMaxDaemonFrameBytes,
        .skip_empty_lines = true,
    }};
    bool write_armed{false};
    bool close_after_flush{false};
  };

  Impl(pike::EventLoop& event_loop, Options opts)
      : loop(event_loop), options(std::move(opts)), lifetime(this) {
    if (options.socket_path.empty()) {
      options.socket_path = ResolveDefaultDaemonSocketPath();
    }
  }

  ~Impl() {
    lifetime.Invalidate();
    Stop();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  pike::Status Start() {
    if (running) {
      return pike::Ok();
    }
    (void)::signal(SIGPIPE, SIG_IGN);
    PIKE_TRY(daemon_detail::EnsureParentDirectory(options.socket_path));
    PIKE_ASSIGN_OR_RETURN(const sockaddr_un addr,
                          daemon_detail::MakeUnixAddr(options.socket_path));

    std::error_code ec;
    if (std::filesystem::exists(options.socket_path, ec)) {
      if (daemon_detail::IsSocketAcceptingConnections(addr)) {
        return pike::Fail(
            pike::ErrorCode::kAlreadyExists,
            "pike daemon is already running at '" + options.socket_path + "'");
      }
      (void)::unlink(options.socket_path.c_str());
    }

    pike::UniqueFd fd{
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd.Valid()) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"socket() failed: "} + std::strerror(errno));
    }
    if (::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "bind('" + options.socket_path +
                            "') failed: " + std::strerror(errno));
    }
    if (::chmod(options.socket_path.c_str(), 0600) != 0) {
      (void)::unlink(options.socket_path.c_str());
      return pike::Fail(pike::ErrorCode::kIoError,
                        "chmod('" + options.socket_path +
                            "') failed: " + std::strerror(errno));
    }
    if (::listen(fd.Get(), daemon_detail::kListenBacklog) != 0) {
      (void)::unlink(options.socket_path.c_str());
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"listen() failed: "} + std::strerror(errno));
    }

    listen_fd = std::move(fd);
    socket_bound = true;
    started_at = pike::EventLoop::Now();
    running = true;
    shutdown_requested = false;
    stop_op = loop.CreateOp();

    const auto weak = lifetime.Weak();
    const pike::Status reg =
        loop.RegisterFd(listen_fd.Get(), EPOLLIN, [weak](std::uint32_t events) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->OnAcceptReady(events);
          }
        });
    if (!reg.has_value()) {
      Stop();
      return reg;
    }

    if (options.install_signal_handlers) {
      if (const pike::Status sig_st = InstallSignalFd(); !sig_st.has_value()) {
        Stop();
        return sig_st;
      }
    }
    return pike::Ok();
  }

  pike::Status InstallSignalFd() {
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::sigprocmask(SIG_BLOCK, &mask, &saved_sigmask) != 0) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"sigprocmask() failed: "} + std::strerror(errno));
    }
    has_saved_sigmask = true;
    const int sfd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"signalfd() failed: "} + std::strerror(errno));
    }
    signal_fd.Reset(sfd);
    const auto weak = lifetime.Weak();
    return loop.RegisterFd(signal_fd.Get(), EPOLLIN, [weak](std::uint32_t) {
      if (Impl* self = weak.Get(); self != nullptr) {
        struct signalfd_siginfo info{};
        while (::read(self->signal_fd.Get(), &info, sizeof(info)) > 0) {
        }
        self->RequestShutdown();
      }
    });
  }

  void RequestShutdown() {
    if (shutdown_requested) return;
    shutdown_requested = true;
    if (listen_fd.Valid()) {
      (void)loop.RemoveFd(listen_fd.Get());
      listen_fd.Close();
    }
    if (clients.empty()) {
      CompleteStop();
    } else {
      for (auto& [cid, client] : clients) {
        (void)cid;
        client->close_after_flush = true;
      }
      FlushOrClosePendingClients();
    }
  }

  void CompleteStop() {
    if (stop_op != 0) {
      const pike::OpId op = std::exchange(stop_op, 0);
      loop.Complete(op);
    }
  }

  void Stop() {
    running = false;
    if (signal_fd.Valid()) {
      (void)loop.RemoveFd(signal_fd.Get());
      signal_fd.Close();
    }
    if (has_saved_sigmask) {
      (void)::sigprocmask(SIG_SETMASK, &saved_sigmask, nullptr);
      has_saved_sigmask = false;
    }
    if (listen_fd.Valid()) {
      (void)loop.RemoveFd(listen_fd.Get());
      listen_fd.Close();
    }
    for (auto& [cid, client] : clients) {
      (void)cid;
      if (client->fd.Valid()) {
        (void)loop.RemoveFd(client->fd.Get());
        client->fd.Close();
      }
    }
    clients.clear();
    sessions.clear();
    shared_http.reset();
    if (socket_bound) {
      (void)::unlink(options.socket_path.c_str());
      socket_bound = false;
    }
    CompleteStop();
  }

  pike::Status RunUntilStopped() {
    if (!running || stop_op == 0) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "daemon server is not running");
    }
    const pike::Status st = loop.RunUntil(
        stop_op, pike::EventLoop::Now() + std::chrono::hours{8760});
    Stop();
    return st;
  }

  Stats CurrentStats() const noexcept {
    const auto elapsed =
        running ? std::chrono::duration_cast<std::chrono::milliseconds>(
                      pike::EventLoop::Now() - started_at)
                      .count()
                : 0;
    return Stats{
        .pid = static_cast<std::int64_t>(::getpid()),
        .uptime_ms = elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0U,
        .active_sessions = sessions.size(),
        .connected_clients = clients.size(),
        .requests_handled = requests_handled,
    };
  }

  void OnAcceptReady(std::uint32_t events) {
    if ((events & (EPOLLERR | EPOLLHUP)) != 0U) {
      RequestShutdown();
      return;
    }
    while (listen_fd.Valid()) {
      const int cfd = ::accept4(listen_fd.Get(), nullptr, nullptr,
                                SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (cfd < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        break;
      }
      const std::uint64_t cid = ++next_client_id;
      auto client = std::make_unique<ClientConn>();
      client->id = cid;
      client->fd.Reset(cfd);
      const auto weak = lifetime.Weak();
      const pike::Status reg = loop.RegisterFd(
          cfd, EPOLLIN | EPOLLRDHUP, [weak, cid](std::uint32_t ev) {
            if (Impl* self = weak.Get(); self != nullptr) {
              self->OnClientEvent(cid, ev);
            }
          });
      if (!reg.has_value()) {
        client->fd.Close();
        continue;
      }
      clients.emplace(cid, std::move(client));
    }
  }

  void CloseClient(std::uint64_t cid) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    if (it->second->fd.Valid()) {
      (void)loop.RemoveFd(it->second->fd.Get());
      it->second->fd.Close();
    }
    clients.erase(it);
    if (shutdown_requested && clients.empty()) {
      CompleteStop();
    }
  }

  void UpdateClientInterest(ClientConn& client) {
    if (!client.fd.Valid()) return;
    const bool want_write = client.framer.HasPendingWrite();
    if (want_write == client.write_armed) return;
    client.write_armed = want_write;
    const std::uint32_t mask =
        EPOLLIN | EPOLLRDHUP | (want_write ? EPOLLOUT : 0U);
    (void)loop.ModifyFd(client.fd.Get(), mask);
  }

  void SendLine(std::uint64_t cid, std::string_view line,
                bool close_after = false) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (close_after) client.close_after_flush = true;
    if (!client.framer.EnqueueLine(line).has_value()) {
      CloseClient(cid);
      return;
    }
    FlushClient(cid);
  }

  void FlushClient(std::uint64_t cid) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (!client.fd.Valid()) return;
    const auto res = client.framer.FlushToFd(client.fd.Get());
    if (!res.has_value()) {
      CloseClient(cid);
      return;
    }
    UpdateClientInterest(client);
    if (!client.framer.HasPendingWrite() && client.close_after_flush) {
      CloseClient(cid);
    }
  }

  void FlushOrClosePendingClients() {
    std::vector<std::uint64_t> ids;
    ids.reserve(clients.size());
    for (const auto& [cid, _] : clients) ids.push_back(cid);
    for (const std::uint64_t cid : ids) {
      FlushClient(cid);
    }
  }

  void OnClientEvent(std::uint64_t cid, std::uint32_t events) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn* client = it->second.get();

    if ((events & EPOLLOUT) != 0U) {
      FlushClient(cid);
      if (!clients.contains(cid)) return;
    }
    if ((events & EPOLLIN) != 0U) {
      std::array<char, daemon_detail::kSocketReadChunkBytes> buf{};
      for (;;) {
        const ssize_t n = ::read(client->fd.Get(), buf.data(), buf.size());
        if (n > 0) {
          std::vector<std::string> lines;
          const auto feed = client->framer.Feed(
              std::string_view{buf.data(), static_cast<std::size_t>(n)},
              [&lines](std::string_view line) { lines.emplace_back(line); });
          if (!feed.has_value()) {
            SendLine(cid,
                     daemon_detail::MakeErrorResponse(std::nullopt, "parse",
                                                      feed.error().message),
                     /*close_after=*/true);
            return;
          }
          for (const std::string& line : lines) {
            if (!clients.contains(cid)) return;
            HandleRequestLine(cid, line);
          }
          if (!clients.contains(cid)) return;
          continue;
        }
        if (n == 0) {
          CloseClient(cid);
          return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        CloseClient(cid);
        return;
      }
    }
    if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U) {
      CloseClient(cid);
    }
  }

  pike::Result<ResidentSession*> OpenOrReuseSession(const std::string& key,
                                                    const std::string& cwd,
                                                    const std::string& model,
                                                    bool in_memory,
                                                    bool& out_reused) {
    if (const auto it = sessions.find(key); it != sessions.end()) {
      out_reused = true;
      return it->second.get();
    }
    out_reused = false;
    auto opts = options.runtime;
    opts.session =
        in_memory ? pike::session::SessionOpenSpec::InMemory()
                  : pike::session::SessionOpenSpec{
                        .mode = pike::session::SessionOpenSpec::Mode::kNew};
    opts.prepare_exec_catalog = false;
    opts.async_mcp_startup = true;
    if (!cwd.empty()) {
      opts.session.cwd = cwd;
      opts.resources.cwd = cwd;
    }
    if (!model.empty()) {
      opts.model_pattern = model;
    }
    if (shared_http == nullptr) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                            pike::HttpClient::Create(loop));
      shared_http = std::make_unique<pike::HttpClient>(std::move(created_http));
    }
    opts.shared_http_client = shared_http.get();
    PIKE_ASSIGN_OR_RETURN(auto ch, pike::frontend::SessionChannel::OpenOnLoop(
                                       loop, std::move(opts)));
    auto sess = std::make_unique<ResidentSession>();
    sess->key = key;
    sess->cwd = ch->Snapshot().cwd;
    sess->model = ch->Snapshot().model;
    sess->channel = std::move(ch);
    ResidentSession* raw = sess.get();
    const auto weak = lifetime.Weak();
    sess->subscription = sess->channel->Subscribe(
        [weak, key](const pike::session::ReadModelEvent& event) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->OnSessionEvent(key, event);
          }
        });
    sessions.emplace(key, std::move(sess));
    return raw;
  }

  void OnSessionEvent(const std::string& key,
                      const pike::session::ReadModelEvent& event) {
    const auto it = sessions.find(key);
    if (it == sessions.end()) return;
    ResidentSession& sess = *it->second;
    if (!sess.active_run.has_value()) return;
    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) return;
    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* turn = std::get_if<pike::session::AssistantTurnRecord>(
              &appended->record)) {
        ++sess.active_run->turns;
        sess.active_run->text = turn->text;
        if (turn->usage)
          daemon_detail::AddUsage(sess.active_run->usage, *turn->usage);
      }
      return;
    }
    const auto* finished =
        std::get_if<pike::session::RunFinished>(&patch->payload);
    if (finished == nullptr) return;

    PendingRun run = std::move(*sess.active_run);
    sess.active_run.reset();
    const auto snap = sess.channel->Snapshot();
    const std::string_view status =
        finished->outcome == pike::session::RunOutcome::kCompleted ? "completed"
        : finished->outcome == pike::session::RunOutcome::kAborted ? "aborted"
                                                                   : "error";
    const std::string resp = daemon_detail::MakeOkResponse(
        run.request_id, "daemon_run", [&](pike::json::Writer& w) {
          w.Field("key", run.session_key);
          w.Field("session_id", snap.session_id);
          w.Field("status", status);
          w.Field("turns", run.turns);
          w.Field("text", run.text);
          w.Key("usage");
          pike::session::WriteTokenUsageJson(w, run.usage, true);
          if (!finished->error_message.empty()) {
            w.Field("error", finished->error_message);
          }
        });
    SendLine(run.client_id, resp);
    if (run.close_after_run) {
      sessions.erase(key);
    }
  }

  void HandleRequestLine(std::uint64_t cid, std::string_view line) {
    ++requests_handled;
    daemon_detail::DaemonRequestWire req;
    const auto decoded = pike::json::FromJsonString(
        line, req, daemon_detail::kDaemonDecodePolicy);
    if (!decoded.has_value()) {
      SendLine(cid, daemon_detail::MakeErrorResponse(std::nullopt, "parse",
                                                     decoded.error().message));
      return;
    }

    if (req.type == "daemon_ping") {
      const Stats st = CurrentStats();
      SendLine(cid, daemon_detail::MakeOkResponse(
                        req.id, "daemon_ping", [&](pike::json::Writer& w) {
                          w.Field("pid", st.pid);
                          w.Field("uptime_ms", st.uptime_ms);
                          w.Field("sessions", st.active_sessions);
                          w.Field("clients", st.connected_clients);
                          w.Field("requests_handled", st.requests_handled);
                          w.Field("socket", options.socket_path);
                        }));
      return;
    }

    if (req.type == "daemon_list_sessions") {
      SendLine(cid,
               daemon_detail::MakeOkResponse(
                   req.id, "daemon_list_sessions", [&](pike::json::Writer& w) {
                     w.BeginArray("sessions");
                     for (const auto& [k, s] : sessions) {
                       if (s->channel->Snapshot().has_deferred_prefix) {
                         (void)s->channel->EnsureFullHistoryLoaded();
                       }
                       const auto snap = s->channel->Snapshot();
                       w.BeginObject();
                       w.Field("key", k);
                       w.Field("session_id", snap.session_id);
                       w.Field("cwd", snap.cwd);
                       w.Field("model", snap.model);
                       w.Field("is_streaming",
                               snap.status ==
                                   pike::session::SessionStatus::kRunning);
                       w.Field("message_count", snap.records.size());
                       w.EndObject();
                     }
                     w.EndArray();
                   }));
      return;
    }

    if (req.type == "daemon_open_session") {
      if (req.key.empty()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_open_session",
                          "daemon_open_session requires non-empty 'key'"));
        return;
      }
      bool reused = false;
      auto sess = OpenOrReuseSession(req.key, req.cwd, req.model, req.in_memory,
                                     reused);
      if (!sess.has_value()) {
        SendLine(cid,
                 daemon_detail::MakeErrorResponse(req.id, "daemon_open_session",
                                                  sess.error().Format()));
        return;
      }
      const auto snap = (*sess)->channel->Snapshot();
      SendLine(cid,
               daemon_detail::MakeOkResponse(
                   req.id, "daemon_open_session", [&](pike::json::Writer& w) {
                     w.Field("key", req.key);
                     w.Field("session_id", snap.session_id);
                     w.Field("cwd", snap.cwd);
                     w.Field("model", snap.model);
                     w.Field("reused", reused);
                   }));
      return;
    }

    if (req.type == "daemon_close_session") {
      const auto it = sessions.find(req.key);
      if (it == sessions.end()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_close_session",
                          "unknown daemon session key '" + req.key + "'"));
        return;
      }
      if (it->second->active_run.has_value() && !req.force) {
        SendLine(cid,
                 daemon_detail::MakeErrorResponse(
                     req.id, "daemon_close_session",
                     "session '" + req.key +
                         "' has a run in flight (pass force: true to abort)"));
        return;
      }
      if (it->second->active_run.has_value()) {
        (void)it->second->channel->Submit(
            pike::session::SessionCommand{pike::session::InterruptRun{}});
      }
      sessions.erase(it);
      SendLine(cid,
               daemon_detail::MakeOkResponse(
                   req.id, "daemon_close_session",
                   [&](pike::json::Writer& w) { w.Field("key", req.key); }));
      return;
    }

    if (req.type == "daemon_run") {
      if (req.prompt.empty()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_run",
                          "daemon_run requires non-empty 'prompt'"));
        return;
      }
      const bool ephemeral = req.key.empty();
      const std::string key =
          ephemeral ? ("__ephemeral_" + std::to_string(++next_ephemeral_id))
                    : req.key;
      bool reused = false;
      auto sess =
          OpenOrReuseSession(key, req.cwd, req.model, req.in_memory, reused);
      if (!sess.has_value()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(req.id, "daemon_run",
                                                       sess.error().Format()));
        return;
      }
      if ((*sess)->active_run.has_value()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_run",
                          "session '" + key + "' already has a run in flight"));
        return;
      }
      (*sess)->active_run = PendingRun{
          .client_id = cid,
          .request_id = req.id,
          .session_key = key,
          .close_after_run = ephemeral,
      };
      const auto submitted = (*sess)->channel->Submit(
          pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = req.prompt, .reject_if_busy = true}});
      if (!submitted.has_value()) {
        (*sess)->active_run.reset();
        if (ephemeral) sessions.erase(key);
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_run", submitted.error().Format()));
      }
      return;
    }

    if (req.type == "daemon_shutdown") {
      SendLine(cid,
               daemon_detail::MakeOkResponse(
                   req.id, "daemon_shutdown",
                   [](pike::json::Writer& w) { w.Field("stopping", true); }),
               /*close_after=*/true);
      RequestShutdown();
      return;
    }

    SendLine(cid, daemon_detail::MakeErrorResponse(
                      req.id, req.type.empty() ? "unknown" : req.type,
                      "unsupported daemon command '" + req.type + "'"));
  }

  pike::EventLoop& loop;
  Options options;
  pike::LifetimeOwner<Impl> lifetime;
  pike::UniqueFd listen_fd{};
  pike::UniqueFd signal_fd{};
  sigset_t saved_sigmask{};
  bool has_saved_sigmask{false};
  bool socket_bound{false};
  bool running{false};
  bool shutdown_requested{false};
  pike::OpId stop_op{0};
  pike::EventLoop::Deadline started_at{};
  std::uint64_t next_client_id{0};
  std::uint64_t next_ephemeral_id{0};
  std::uint64_t requests_handled{0};
  std::unordered_map<std::uint64_t, std::unique_ptr<ClientConn>> clients{};
  // Declared before sessions so every ResidentSession tears down before the
  // shared HTTP/2 + TLS connection pool is released.
  std::unique_ptr<pike::HttpClient> shared_http{};
  std::unordered_map<std::string, std::unique_ptr<ResidentSession>> sessions{};
};

DaemonServer::DaemonServer(pike::EventLoop& loop, Options options)
    : impl_(std::make_unique<Impl>(loop, std::move(options))) {}

DaemonServer::~DaemonServer() = default;

pike::Status DaemonServer::Start() { return impl_->Start(); }
void DaemonServer::Stop() { impl_->Stop(); }
pike::Status DaemonServer::RunUntilStopped() {
  return impl_->RunUntilStopped();
}
bool DaemonServer::IsRunning() const noexcept { return impl_->running; }
const std::string& DaemonServer::SocketPath() const noexcept {
  return impl_->options.socket_path;
}
DaemonServer::Stats DaemonServer::CurrentStats() const noexcept {
  return impl_->CurrentStats();
}

pike::Result<std::string> SendDaemonRequest(std::string_view socket_path,
                                            std::string_view request_json,
                                            std::uint64_t timeout_ms) {
  (void)::signal(SIGPIPE, SIG_IGN);
  pike::EventLoop loop;
  const auto deadline =
      pike::EventLoop::Now() + std::chrono::milliseconds{timeout_ms};
  PIKE_ASSIGN_OR_RETURN(pike::UniqueFd fd, daemon_detail::ConnectUnixSocket(
                                               loop, socket_path, deadline));

  pike::PipeFramer framer{pike::PipeFramerLimits{
      .max_inbound_line_bytes = daemon_detail::kMaxDaemonFrameBytes,
      .max_outbound_bytes = daemon_detail::kMaxDaemonFrameBytes,
      .skip_empty_lines = true,
  }};
  PIKE_TRY(framer.EnqueueLine(request_json));

  const pike::OpId op = loop.CreateOp();
  std::optional<std::string> response;
  std::optional<pike::Error> io_err;
  bool write_armed = true;

  auto fail_io = [&](pike::Error err) {
    if (!io_err.has_value()) io_err = std::move(err);
    loop.Complete(op);
  };

  auto flush_out = [&]() {
    if (!framer.HasPendingWrite()) return;
    const auto res = framer.FlushToFd(fd.Get());
    if (!res.has_value()) {
      fail_io(res.error());
      return;
    }
    if (!framer.HasPendingWrite() && write_armed) {
      write_armed = false;
      (void)loop.ModifyFd(fd.Get(), EPOLLIN | EPOLLRDHUP);
    }
  };

  PIKE_TRY(loop.RegisterFd(
      fd.Get(), EPOLLIN | EPOLLOUT | EPOLLRDHUP, [&](std::uint32_t events) {
        if (response.has_value() || io_err.has_value()) return;
        if ((events & EPOLLOUT) != 0U) {
          flush_out();
          if (io_err.has_value()) return;
        }
        if ((events & EPOLLIN) != 0U) {
          std::array<char, daemon_detail::kSocketReadChunkBytes> buf{};
          for (;;) {
            const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
            if (n > 0) {
              const auto feed = framer.Feed(
                  std::string_view{buf.data(), static_cast<std::size_t>(n)},
                  [&response](std::string_view line) {
                    if (!response.has_value()) response = std::string{line};
                  });
              if (!feed.has_value()) {
                fail_io(feed.error());
                return;
              }
              if (response.has_value()) {
                loop.Complete(op);
                return;
              }
              continue;
            }
            if (n == 0) {
              fail_io(pike::MakeError(
                  pike::ErrorCode::kIoError,
                  "pike daemon closed connection before responding"));
              return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            fail_io(pike::MakeError(
                pike::ErrorCode::kIoError,
                std::string{"read() from daemon socket failed: "} +
                    std::strerror(errno)));
            return;
          }
        }
        if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U &&
            !response.has_value()) {
          fail_io(pike::MakeError(
              pike::ErrorCode::kIoError,
              "pike daemon closed connection before responding"));
        }
      }));

  flush_out();
  if (!io_err.has_value() && !response.has_value()) {
    const pike::Status wait = loop.RunUntil(op, deadline);
    if (!wait.has_value() && !io_err.has_value() && !response.has_value()) {
      io_err = pike::MakeError(pike::ErrorCode::kTimeout,
                               "timed out waiting for pike daemon response");
    }
  }
  (void)loop.RemoveFd(fd.Get());

  if (io_err.has_value()) {
    return std::unexpected(std::move(*io_err));
  }
  if (!response.has_value()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "pike daemon returned no response");
  }
  return std::move(*response);
}

std::string FormatDaemonHelp() {
  return "Usage:\n"
         "  pike daemon start [--socket <path>] [RUNTIME OPTIONS]\n"
         "  pike daemon status [--socket <path>] [--json]\n"
         "  pike daemon stop [--socket <path>]\n"
         "  pike daemon sessions [--socket <path>] [--json]\n"
         "  pike daemon exec [--socket <path>] [--key <key>] [--cwd <dir>] "
         "[--model <pattern>] [--json] <prompt...>\n";
}

namespace {

int RunDaemonStart(std::span<const std::string_view> tail) {
  DaemonServer::Options opts{};
  opts.install_signal_handlers = true;
  std::optional<std::string> thinking_arg;
  const char* env_offline = std::getenv("PIKE_OFFLINE");
  opts.runtime.offline =
      env_offline != nullptr && detail::IsTruthyEnvFlag(env_offline);

  const std::array<detail::ArgSpec, 12> specs = {{
      detail::ArgSpec::Str("--socket", &opts.socket_path),
      detail::ArgSpec::Str("--provider", &opts.runtime.provider_override),
      detail::ArgSpec::Str("--model", &opts.runtime.model_pattern),
      detail::ArgSpec::Str("--api-key", &opts.runtime.api_key_override),
      detail::ArgSpec::Opt("--thinking", &thinking_arg),
      detail::ArgSpec::Flag("--offline", &opts.runtime.offline),
      detail::ArgSpec::Flag("--no-tools", &opts.runtime.tools.no_tools, "-nt"),
      detail::ArgSpec::Flag("--no-mcp", &opts.runtime.tools.no_mcp),
      detail::ArgSpec::Flag("--no-context-files",
                            &opts.runtime.resources.no_context_files, "-nc"),
      detail::ArgSpec::Flag("--no-skills", &opts.runtime.resources.no_skills,
                            "-ns"),
      detail::ArgSpec::Flag("--no-prompt-templates",
                            &opts.runtime.resources.no_prompt_templates, "-np"),
      detail::ArgSpec::Flag("--no-themes", &opts.runtime.resources.no_themes),
  }};
  auto parsed = detail::ParseArgs(
      tail, specs, {.error_style = detail::ArgErrorStyle::kSubcommand});
  if (!parsed.has_value()) {
    detail::EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    detail::EmitOut(FormatDaemonHelp());
    return 0;
  }
  if (!parsed->positionals.empty()) {
    detail::EmitErr(
        "Error: 'pike daemon start' accepts no positional arguments");
    return 2;
  }
  if (thinking_arg.has_value()) {
    const auto lvl = pike::ai::ParseThinkingLevel(*thinking_arg);
    if (!lvl.has_value()) {
      detail::EmitErr("Error: invalid thinking level '" + *thinking_arg + "'");
      return 2;
    }
    opts.runtime.thinking_level = lvl;
  }

  pike::EventLoop loop;
  DaemonServer server{loop, std::move(opts)};
  if (const auto st = server.Start(); !st.has_value()) {
    detail::EmitErr(pike::FormatError(st.error()));
    return 1;
  }
  const auto run = server.RunUntilStopped();
  if (!run.has_value()) {
    detail::EmitErr(pike::FormatError(run.error()));
    return 1;
  }
  return 0;
}

int RunDaemonClientCommand(std::string_view sub,
                           std::span<const std::string_view> tail) {
  std::string socket_path = ResolveDefaultDaemonSocketPath();
  std::string key;
  std::string cwd;
  std::string model;
  bool json_output = false;

  const std::array<detail::ArgSpec, 5> specs = {{
      detail::ArgSpec::Str("--socket", &socket_path),
      detail::ArgSpec::Str("--key", &key),
      detail::ArgSpec::Str("--cwd", &cwd),
      detail::ArgSpec::Str("--model", &model),
      detail::ArgSpec::Flag("--json", &json_output),
  }};
  auto parsed =
      detail::ParseArgs(tail, specs,
                        {.allow_dashdash = true,
                         .error_style = detail::ArgErrorStyle::kSubcommand});
  if (!parsed.has_value()) {
    detail::EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    detail::EmitOut(FormatDaemonHelp());
    return 0;
  }

  pike::json::Writer req;
  req.BeginObject();
  req.Field("id", "1");
  if (sub == "status") {
    req.Field("type", "daemon_ping");
  } else if (sub == "stop") {
    req.Field("type", "daemon_shutdown");
  } else if (sub == "sessions") {
    req.Field("type", "daemon_list_sessions");
  } else if (sub == "exec") {
    const std::string prompt = detail::JoinStrings(parsed->positionals, " ");
    if (prompt.empty()) {
      detail::EmitErr("Error: 'pike daemon exec' requires a prompt");
      return 2;
    }
    req.Field("type", "daemon_run");
    req.Field("prompt", prompt);
    if (!key.empty()) req.Field("key", key);
    if (!cwd.empty()) req.Field("cwd", cwd);
    if (!model.empty()) req.Field("model", model);
  }
  req.EndObject();

  const std::uint64_t timeout_ms = sub == "exec" ? 300'000U : 10'000U;
  auto resp = SendDaemonRequest(socket_path, req.Finish(), timeout_ms);
  if (!resp.has_value()) {
    detail::EmitErr(pike::FormatError(resp.error()));
    return 1;
  }
  const auto doc = pike::json::ParseDoc(*resp);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    detail::EmitErr("Error: invalid JSON response from pike daemon");
    return 1;
  }
  const auto root = doc->Root();
  const bool ok = root.GetBool("success").value_or(false);
  if (json_output) {
    detail::EmitOut(*resp);
    return ok ? 0 : 1;
  }
  if (!ok) {
    detail::EmitErr(
        std::string{root.GetString("error").value_or("daemon request failed")});
    return 1;
  }
  const auto data = root.Find("data");
  if (sub == "status") {
    std::fprintf(
        stdout,
        "pike daemon running (pid=%lld, uptime=%llums, sessions=%zu, "
        "clients=%zu, requests=%llu, socket=%s)\n",
        static_cast<long long>(data.GetInt64("pid").value_or(0)),
        static_cast<unsigned long long>(
            data.GetUint64("uptime_ms").value_or(0)),
        static_cast<std::size_t>(data.GetUint64("sessions").value_or(0)),
        static_cast<std::size_t>(data.GetUint64("clients").value_or(0)),
        static_cast<unsigned long long>(
            data.GetUint64("requests_handled").value_or(0)),
        std::string{data.GetString("socket").value_or(socket_path)}.c_str());
    return 0;
  }
  if (sub == "stop") {
    detail::EmitOut("pike daemon stopped");
    return 0;
  }
  if (sub == "sessions") {
    const auto list = data.Find("sessions");
    if (!list.IsArray() || list.Size() == 0U) {
      detail::EmitOut("No active daemon sessions.");
      return 0;
    }
    for (auto it = list.ArrayIter(); it.Next();) {
      const auto s = it.Value();
      std::fprintf(stdout, "%-20s %-16s msgs=%-4llu %s\n",
                   std::string{s.GetString("key").value_or("")}.c_str(),
                   std::string{s.GetString("model").value_or("")}.c_str(),
                   static_cast<unsigned long long>(
                       s.GetUint64("message_count").value_or(0)),
                   std::string{s.GetString("cwd").value_or("")}.c_str());
    }
    return 0;
  }
  if (sub == "exec") {
    const std::string_view status = data.GetString("status").value_or("error");
    const std::string_view text = data.GetString("text").value_or("");
    if (!text.empty()) {
      detail::EmitOut(text);
    }
    if (status != "completed") {
      if (const auto err = data.GetString("error"); err && !err->empty()) {
        detail::EmitErr(*err);
      }
      return 1;
    }
    return 0;
  }
  return 0;
}

}  // namespace

int RunDaemonCommand(std::span<const std::string_view> args) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    detail::EmitOut(FormatDaemonHelp());
    return 0;
  }
  const std::string_view sub = args[0];
  const auto tail = args.subspan(1);
  if (sub == "start") {
    return RunDaemonStart(tail);
  }
  if (sub == "status" || sub == "stop" || sub == "sessions" || sub == "exec") {
    return RunDaemonClientCommand(sub, tail);
  }
  detail::EmitErr("Error: unknown daemon subcommand '" + std::string{sub} +
                  "'\n" + FormatDaemonHelp());
  return 2;
}

}  // namespace pike::cli
