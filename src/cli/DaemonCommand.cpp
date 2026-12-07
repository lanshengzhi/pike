#include "pike/cli/DaemonCommand.hpp"

#include "CliUtils.hpp"
#include "JsonEventStream.hpp"
#include "pike/cli/RpcMode.hpp"
#include "pike/ai/StreamEvent.hpp"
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
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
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
constexpr std::size_t kMaxDaemonOutboundBytes = std::size_t{64} * 1024U * 1024U;
constexpr std::size_t kSocketReadChunkBytes = 16384U;
constexpr int kListenBacklog = 64;
constexpr std::uint64_t kMaxIdleTtlMs =
    std::uint64_t{100} * 365U * 24U * 60U * 60U * 1000U;

[[nodiscard]] pike::Result<std::chrono::milliseconds> ParseIdleTtlDuration(
    std::string_view raw) {
  auto fail = [&]() {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Error: invalid --idle-ttl duration '" + std::string{raw} +
            "' (expected positive duration with unit ms/s/m/h, e.g. 30m, "
            "500ms, 10s, 2h, or 0 to disable)");
  };
  if (raw.empty()) return fail();
  if (raw == "0") return std::chrono::milliseconds{0};

  std::size_t pos = 0;
  std::uint64_t total_ms = 0;
  while (pos < raw.size()) {
    const std::size_t num_start = pos;
    while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
      ++pos;
    }
    if (pos == num_start || pos >= raw.size()) return fail();

    std::uint64_t value = 0;
    const auto parsed_num = detail::ParseUnsignedInt<std::uint64_t>(
        raw.substr(num_start, pos - num_start));
    if (!parsed_num.has_value()) return fail();
    value = *parsed_num;

    const std::size_t unit_start = pos;
    while (pos < raw.size() && raw[pos] >= 'a' && raw[pos] <= 'z') {
      ++pos;
    }
    const std::string_view unit = raw.substr(unit_start, pos - unit_start);
    std::uint64_t mult = 0;
    if (unit == "ms") {
      mult = 1U;
    } else if (unit == "s") {
      mult = 1'000U;
    } else if (unit == "m") {
      mult = 60'000U;
    } else if (unit == "h") {
      mult = 3'600'000U;
    } else {
      return fail();
    }

    if (value > kMaxIdleTtlMs / mult) return fail();
    const std::uint64_t part_ms = value * mult;
    if (part_ms > kMaxIdleTtlMs - total_ms) return fail();
    total_ms += part_ms;
  }
  return std::chrono::milliseconds{static_cast<std::int64_t>(total_ms)};
}

struct DaemonImageWire {
  std::string data{};
  std::string mime_type{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = DaemonImageWire;
    return std::tuple{
        Field("data", &T::data),
        Field("mime_type", &T::mime_type),
    };
  }
};

struct DaemonRequestWire {
  std::optional<std::string> id{};
  std::string type{};
  std::string key{};
  std::string cwd{};
  std::string provider{};
  std::string model{};
  std::vector<std::string> models{};
  std::optional<std::string> thinking{};
  std::string prompt{};
  std::vector<std::string> prompts{};
  std::vector<DaemonImageWire> images{};
  bool in_memory{true};
  bool force{false};
  bool stream_events{false};
  std::optional<std::string> session_mode{};
  std::string session_arg{};
  std::string session_id{};
  std::string session_dir{};
  std::string session_name{};
  bool has_runtime_flags{false};
  std::optional<bool> offline{};
  std::optional<bool> background_tasks{};
  std::vector<std::string> tools{};
  std::vector<std::string> exclude_tools{};
  std::optional<std::string> codemode_mode{};
  std::optional<bool> no_builtin_tools{};
  std::optional<bool> no_tools{};
  std::optional<bool> no_mcp{};
  std::optional<bool> project_trust{};
  std::optional<bool> no_context_files{};
  std::optional<bool> no_skills{};
  std::optional<bool> no_prompt_templates{};
  std::optional<bool> no_themes{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = DaemonRequestWire;
    return std::tuple{
        Field("id", &T::id),
        Field("type", &T::type),
        Field("key", &T::key),
        Field("cwd", &T::cwd),
        Field("provider", &T::provider),
        Field("model", &T::model),
        Field("models", &T::models),
        Field("thinking", &T::thinking),
        Field("prompt", &T::prompt),
        Field("prompts", &T::prompts),
        Field("images", &T::images),
        Field("in_memory", &T::in_memory),
        Field("force", &T::force),
        Field("stream_events", &T::stream_events),
        Field("session_mode", &T::session_mode),
        Field("session_arg", &T::session_arg),
        Field("session_id", &T::session_id),
        Field("session_dir", &T::session_dir),
        Field("session_name", &T::session_name),
        Field("has_runtime_flags", &T::has_runtime_flags),
        Field("offline", &T::offline),
        Field("background_tasks", &T::background_tasks),
        Field("tools", &T::tools),
        Field("exclude_tools", &T::exclude_tools),
        Field("codemode_mode", &T::codemode_mode),
        Field("no_builtin_tools", &T::no_builtin_tools),
        Field("no_tools", &T::no_tools),
        Field("no_mcp", &T::no_mcp),
        Field("project_trust", &T::project_trust),
        Field("no_context_files", &T::no_context_files),
        Field("no_skills", &T::no_skills),
        Field("no_prompt_templates", &T::no_prompt_templates),
        Field("no_themes", &T::no_themes),
    };
  }
};

std::string_view FinishReasonName(pike::ai::FinishReason reason) noexcept {
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "tool_calls";
    case pike::ai::FinishReason::kContentFilter:
      return "content_filter";
  }
  return "stop";
}

pike::Result<pike::session::SessionOpenSpec::Mode> ParseSessionOpenMode(
    std::string_view raw) {
  using Mode = pike::session::SessionOpenSpec::Mode;
  if (raw == "new") return Mode::kNew;
  if (raw == "continue") return Mode::kContinue;
  if (raw == "open") return Mode::kOpen;
  if (raw == "fork") return Mode::kFork;
  if (raw == "session_id") return Mode::kSessionId;
  if (raw == "in_memory") return Mode::kInMemory;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid session_mode '" + std::string{raw} + "'");
}

std::vector<std::string> CollectStartupWarnings(
    const pike::frontend::SessionChannel& channel) {
  std::vector<std::string> warnings;
  for (const auto& d : channel.StartupDiagnostics()) {
    if (!d.empty()) warnings.push_back(d);
  }
  for (const auto& d : channel.Snapshot().resources.diagnostics) {
    if (d.scope == "compaction" && !d.message.empty()) {
      warnings.push_back(d.message);
    }
  }
  return warnings;
}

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
                              std::string_view command, std::string_view error,
                              std::string_view error_phase = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (id.has_value()) w.Field("id", *id);
  w.Field("type", "response");
  w.Field("command", command);
  w.Field("success", false);
  w.Field("error", error);
  if (!error_phase.empty()) w.Field("error_phase", error_phase);
  w.EndObject();
  return w.Finish();
}

std::string MakeWarningLine(std::string_view message) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "daemon_warning");
  w.Field("message", message);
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

std::string ResolveCurrentAgentDir(std::string_view override_dir = {}) {
  if (const auto dir = pike::config::ResolveConfigDir(override_dir);
      dir.has_value() && !dir->empty()) {
    return pike::config::CanonicalizePath(*dir);
  }
  return {};
}

std::string_view SessionOpenModeName(
    pike::session::SessionOpenSpec::Mode mode) noexcept {
  using Mode = pike::session::SessionOpenSpec::Mode;
  switch (mode) {
    case Mode::kNew:
      return "new";
    case Mode::kContinue:
      return "continue";
    case Mode::kOpen:
      return "open";
    case Mode::kFork:
      return "fork";
    case Mode::kSessionId:
      return "session_id";
    case Mode::kInMemory:
      return "in_memory";
  }
  return "new";
}

bool HasNonEmptyEnv(const char* name) noexcept {
  const char* v = std::getenv(name);
  return v != nullptr && v[0] != '\0';
}

std::optional<std::string> FindDaemonBypassReason(
    const pike::frontend::SessionChannel::Options& runtime) {
  if (!runtime.api_key_override.empty()) return "--api-key";
  if (HasNonEmptyEnv("PIKE_MOCK_SSE")) return "PIKE_MOCK_SSE";
  if (HasNonEmptyEnv("PIKE_MOCK_SSE_DIR")) return "PIKE_MOCK_SSE_DIR";
  if (HasNonEmptyEnv("PIKE_TRACE")) return "PIKE_TRACE";
  if (runtime.resources.system_prompt.has_value()) {
    return "--system-prompt";
  }
  if (!runtime.resources.append_system_prompt.empty()) {
    return "--append-system-prompt";
  }
  if (!runtime.resources.additional_skill_paths.empty()) {
    return "--skill";
  }
  if (!runtime.resources.additional_prompt_template_paths.empty()) {
    return "--prompt-template";
  }
  if (!runtime.resources.additional_theme_paths.empty()) {
    return "--theme";
  }
  return std::nullopt;
}

std::string ResolveClientCwd(std::string_view override_cwd) {
  if (!override_cwd.empty()) {
    return pike::config::ResolvePath(override_cwd);
  }
  std::error_code ec;
  const auto cur = std::filesystem::current_path(ec);
  if (!ec && !cur.empty()) {
    return pike::config::ResolvePath(cur.string());
  }
  return {};
}

pike::Status EnableNonBlockingFd(int fd, std::string_view label) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_GETFL) failed: ",
                                    std::strerror(errno)}));
  }
  if ((flags & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_SETFL) failed: ",
                                    std::strerror(errno)}));
  }
  return pike::Ok();
}

pike::Status EnableNonBlockingStdout(int fd) {
  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"fstat(stdout) failed: "} + std::strerror(errno));
  }
  if (S_ISREG(st.st_mode)) return pike::Ok();
  return EnableNonBlockingFd(fd, "stdout");
}

struct ScopedSignalFd {
  pike::EventLoop& loop;
  pike::UniqueFd fd{};
  sigset_t saved_mask{};
  bool has_saved_mask{false};
  bool registered{false};

  explicit ScopedSignalFd(pike::EventLoop& l) noexcept : loop(l) {}

  ~ScopedSignalFd() { Close(); }

  ScopedSignalFd(const ScopedSignalFd&) = delete;
  ScopedSignalFd& operator=(const ScopedSignalFd&) = delete;
  ScopedSignalFd(ScopedSignalFd&&) = delete;
  ScopedSignalFd& operator=(ScopedSignalFd&&) = delete;

  pike::Status Install(std::function<void(int)> on_signal) {
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::sigprocmask(SIG_BLOCK, &mask, &saved_mask) != 0) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"sigprocmask() failed: "} + std::strerror(errno));
    }
    has_saved_mask = true;
    const int sfd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) {
      Close();
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"signalfd() failed: "} + std::strerror(errno));
    }
    fd.Reset(sfd);
    const pike::Status reg = loop.RegisterFd(
        fd.Get(), EPOLLIN, [this, cb = std::move(on_signal)](std::uint32_t) {
          struct signalfd_siginfo info{};
          int last_sig = 0;
          while (::read(fd.Get(), &info, sizeof(info)) > 0) {
            last_sig = static_cast<int>(info.ssi_signo);
          }
          if (last_sig != 0 && cb) {
            auto local_cb = cb;
            local_cb(last_sig);
          }
        });
    if (!reg.has_value()) {
      Close();
      return reg;
    }
    registered = true;
    return pike::Ok();
  }

  void Close() noexcept {
    if (registered && fd.Valid()) {
      (void)loop.RemoveFd(fd.Get());
      registered = false;
    }
    fd.Close();
    if (has_saved_mask) {
      (void)::sigprocmask(SIG_SETMASK, &saved_mask, nullptr);
      has_saved_mask = false;
    }
  }
};

pike::Result<std::string> SendOneLineOnConnectedFd(
    pike::EventLoop& loop, int fd, std::string_view request_json,
    pike::EventLoop::Deadline deadline) {
  pike::PipeFramer framer{pike::PipeFramerLimits{
      .max_inbound_line_bytes = kMaxDaemonFrameBytes,
      .max_outbound_bytes = kMaxDaemonOutboundBytes,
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
    const auto res = framer.FlushToFd(fd);
    if (!res.has_value()) {
      fail_io(res.error());
      return;
    }
    if (!framer.HasPendingWrite() && write_armed) {
      write_armed = false;
      (void)loop.ModifyFd(fd, EPOLLIN | EPOLLRDHUP);
    }
  };

  PIKE_TRY(loop.RegisterFd(
      fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, [&](std::uint32_t events) {
        if (response.has_value() || io_err.has_value()) return;
        if ((events & EPOLLOUT) != 0U) {
          flush_out();
          if (io_err.has_value()) return;
        }
        if ((events & EPOLLIN) != 0U) {
          std::array<char, kSocketReadChunkBytes> buf{};
          for (;;) {
            const ssize_t n = ::read(fd, buf.data(), buf.size());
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
  (void)loop.RemoveFd(fd);

  if (io_err.has_value()) return std::unexpected(std::move(*io_err));
  if (!response.has_value()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "pike daemon returned no response");
  }
  return std::move(*response);
}

void WriteDaemonSessionRuntimeFields(
    pike::json::Writer& w,
    const pike::frontend::SessionChannel::Options& runtime,
    std::string_view session_key) {
  const std::string cwd = ResolveClientCwd(runtime.session.cwd);
  if (!session_key.empty()) w.Field("key", session_key);
  if (!cwd.empty()) w.Field("cwd", cwd);
  if (!runtime.provider_override.empty()) {
    w.Field("provider", runtime.provider_override);
  }
  if (!runtime.model_pattern.empty()) {
    w.Field("model", runtime.model_pattern);
  }
  if (!runtime.model_scope_patterns.empty()) {
    w.StrArrayField("models", runtime.model_scope_patterns);
  }
  if (runtime.thinking_level.has_value()) {
    w.Field("thinking", pike::ai::ThinkingLevelName(*runtime.thinking_level));
  }
  w.Field("session_mode", SessionOpenModeName(runtime.session.mode));
  if (!runtime.session.session_arg.empty()) {
    const std::string arg =
        runtime.session.session_arg.ends_with(".jsonl")
            ? pike::config::ResolvePath(runtime.session.session_arg)
            : runtime.session.session_arg;
    w.Field("session_arg", arg);
  }
  if (!runtime.session.session_id.empty()) {
    w.Field("session_id", runtime.session.session_id);
  }
  if (!runtime.session.session_dir.empty()) {
    w.Field("session_dir",
            pike::config::ResolvePath(runtime.session.session_dir));
  }
  if (!runtime.session.name.empty()) {
    w.Field("session_name", runtime.session.name);
  }
  w.Field("has_runtime_flags", true);
  w.Field("offline", runtime.offline);
  w.Field("background_tasks", runtime.background_tasks_enabled);
  if (!runtime.tools.tools.empty()) {
    w.StrArrayField("tools", runtime.tools.tools);
  }
  if (!runtime.tools.exclude_tools.empty()) {
    w.StrArrayField("exclude_tools", runtime.tools.exclude_tools);
  }
  if (runtime.tools.codemode_mode.has_value()) {
    w.Field("codemode_mode",
            pike::tools::CodemodeModeName(*runtime.tools.codemode_mode));
  }
  w.Field("no_builtin_tools", runtime.tools.no_builtin_tools);
  w.Field("no_tools", runtime.tools.no_tools);
  w.Field("no_mcp", runtime.tools.no_mcp);
  if (runtime.resources.project_trust_override.has_value()) {
    w.Field("project_trust", *runtime.resources.project_trust_override);
  }
  w.Field("no_context_files", runtime.resources.no_context_files);
  w.Field("no_skills", runtime.resources.no_skills);
  w.Field("no_prompt_templates", runtime.resources.no_prompt_templates);
  w.Field("no_themes", runtime.resources.no_themes);
}

std::string BuildDaemonPrintRunRequest(const PrintOptions& options,
                                       std::string_view session_key) {
  const bool json_mode = options.output_mode == PrintOutputMode::kJson;
  pike::json::Writer w;
  w.BeginObject();
  w.Field("id", "run");
  w.Field("type", "daemon_run");
  w.Field("stream_events", json_mode);
  w.StrArrayField("prompts", options.prompts);
  if (!options.initial_images.empty()) {
    w.BeginArray("images");
    for (const auto& img : options.initial_images) {
      w.BeginObject();
      w.Field("data", img.data);
      w.Field("mime_type", img.mime_type);
      w.EndObject();
    }
    w.EndArray();
  }
  WriteDaemonSessionRuntimeFields(w, options.runtime, session_key);
  w.EndObject();
  return w.Finish();
}

std::string BuildDaemonAttachRpcRequest(const RpcOptions& options,
                                        std::string_view session_key) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("id", "attach");
  w.Field("type", "daemon_attach_rpc");
  WriteDaemonSessionRuntimeFields(w, options.runtime, session_key);
  w.EndObject();
  return w.Finish();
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
    bool stream_events{false};
    std::vector<std::string> prompts{};
    std::size_t next_prompt_index{0};
    std::vector<std::string> warnings{};
    detail::JsonEventEmitter emitter{};
    std::uint64_t turns{0};
    pike::ai::TokenUsage usage{};
    std::string text{};
    pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  };

  struct SessionCreationProfile {
    std::string canonical_cwd{};
    std::string canonical_session_dir{};
    std::string session_arg{};
    bool persisted{false};
    bool background_tasks_enabled{false};
    bool has_runtime_flags{false};
    pike::frontend::SessionChannel::ToolFlags tools{};
    std::optional<bool> project_trust_override{};
    bool no_context_files{false};
    bool no_skills{false};
    bool no_prompt_templates{false};
    bool no_themes{false};
  };

  struct ResidentSession {
    std::string key{};
    std::string cwd{};
    std::string model{};
    bool ephemeral{false};
    pike::EventLoop::Deadline last_activity_at{pike::EventLoop::Now()};
    std::uint64_t last_activity_seq{0};
    SessionCreationProfile creation{};
    std::optional<std::uint64_t> attached_client_id{};
    std::optional<PendingRun> active_run{};
    std::unique_ptr<pike::frontend::SessionChannel> channel{};
    pike::session::ReadModelSubscription subscription{};
    pike::ScopedLoopTimer next_prompt_timer{};
  };

  struct ClientConn {
    std::uint64_t id{0};
    pike::UniqueFd fd{};
    pike::PipeFramer framer{pike::PipeFramerLimits{
        .max_inbound_line_bytes = daemon_detail::kMaxDaemonFrameBytes,
        .max_outbound_bytes = daemon_detail::kMaxDaemonOutboundBytes,
        .skip_empty_lines = true,
    }};
    std::uint32_t epoll_mask{EPOLLIN | EPOLLRDHUP};
    bool close_after_flush{false};
    bool rpc_passthrough{false};
    bool rpc_eof_received{false};
    bool rpc_ephemeral_session{false};
    bool rpc_write_failed{false};
    bool close_scheduled{false};
    std::string rpc_session_key{};
    // Declared LAST so reverse destruction cancels the timer and unsubscribes
    // RpcSessionHost before any other ClientConn state; `clients` itself is
    // declared after `sessions` in `DaemonServer::Impl`.
    std::unique_ptr<RpcSessionHost> rpc_host{};
    pike::ScopedLoopTimer close_timer{};
  };

  Impl(pike::EventLoop& event_loop, Options opts)
      : loop(event_loop),
        options(std::move(opts)),
        resolved_agent_dir(daemon_detail::ResolveCurrentAgentDir(
            options.runtime.resources.config_dir)),
        lifetime(this) {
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
    if (options.idle_ttl < std::chrono::milliseconds{0} ||
        static_cast<std::uint64_t>(options.idle_ttl.count()) >
            daemon_detail::kMaxIdleTtlMs) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "daemon idle_ttl must be non-negative");
    }
    if (options.max_sessions == 0U) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "daemon max_sessions must be at least 1");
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
    idle_sweep_deadline.reset();
    idle_sweep_timer.Cancel();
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
    idle_sweep_deadline.reset();
    idle_sweep_timer.Cancel();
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
      client->close_timer.Cancel();
      if (client->rpc_host) {
        client->rpc_host->SetOnIdle({});
      }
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

  void TouchSession(ResidentSession& sess) noexcept {
    sess.last_activity_at = pike::EventLoop::Now();
    sess.last_activity_seq = ++next_activity_seq;
  }

  [[nodiscard]] static bool IsEvictable(const ResidentSession& sess) noexcept {
    if (sess.ephemeral) return false;
    if (sess.attached_client_id.has_value()) return false;
    if (sess.active_run.has_value()) return false;
    if (sess.channel == nullptr) return false;
    return sess.channel->Snapshot().quiescent();
  }

  void EraseSession(const std::string& key) {
    const auto it = sessions.find(key);
    if (it == sessions.end()) return;
    auto doomed = std::move(it->second);
    sessions.erase(it);
    doomed->subscription.Reset();
    doomed->next_prompt_timer.Cancel();
    doomed.reset();
  }

  void ScheduleDeferredEraseSession(const std::string& key) {
    const auto it = sessions.find(key);
    if (it == sessions.end()) return;
    const auto weak = lifetime.Weak();
    it->second->next_prompt_timer.ScheduleAfter(
        loop, std::chrono::milliseconds{0}, [weak, key]() {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->EraseSession(key);
            if (weak.Alive()) {
              self->ScheduleIdleSweep();
            }
          }
        });
  }

  void ScheduleIdleSweep() {
    if (!running || shutdown_requested ||
        options.idle_ttl <= std::chrono::milliseconds{0}) {
      idle_sweep_deadline.reset();
      idle_sweep_timer.Cancel();
      return;
    }
    std::optional<pike::EventLoop::Deadline> earliest_expiry;
    for (const auto& [k, s] : sessions) {
      (void)k;
      if (!IsEvictable(*s)) continue;
      const auto expiry = s->last_activity_at + options.idle_ttl;
      if (!earliest_expiry.has_value() || expiry < *earliest_expiry) {
        earliest_expiry = expiry;
      }
    }
    if (!earliest_expiry.has_value()) {
      idle_sweep_deadline.reset();
      idle_sweep_timer.Cancel();
      return;
    }
    if (idle_sweep_timer.Active() && idle_sweep_deadline.has_value() &&
        *idle_sweep_deadline == *earliest_expiry) {
      return;
    }
    idle_sweep_deadline = *earliest_expiry;
    const auto weak = lifetime.Weak();
    idle_sweep_timer.Schedule(loop, *earliest_expiry, [weak]() {
      if (Impl* self = weak.Get(); self != nullptr) {
        self->idle_sweep_deadline.reset();
        self->SweepIdleSessions();
      }
    });
  }

  void SweepIdleSessions() {
    if (!running || shutdown_requested ||
        options.idle_ttl <= std::chrono::milliseconds{0}) {
      return;
    }
    const auto now = pike::EventLoop::Now();
    std::vector<std::string> expired_keys;
    for (const auto& [k, s] : sessions) {
      if (in_session_event_key == k || !IsEvictable(*s)) continue;
      if (now - s->last_activity_at >= options.idle_ttl) {
        expired_keys.push_back(k);
      }
    }
    const auto weak = lifetime.Weak();
    for (const std::string& key : expired_keys) {
      if (!weak.Alive()) return;
      if (in_session_event_key == key) continue;
      const auto it = sessions.find(key);
      if (it == sessions.end() || !IsEvictable(*it->second)) continue;
      if (pike::EventLoop::Now() - it->second->last_activity_at <
          options.idle_ttl) {
        continue;
      }
      EraseSession(key);
    }
    if (!weak.Alive()) return;
    ScheduleIdleSweep();
  }

  void CloseClient(std::uint64_t cid) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    std::unique_ptr<ClientConn> closing = std::move(it->second);
    clients.erase(it);
    closing->close_timer.Cancel();
    if (closing->fd.Valid()) {
      (void)loop.RemoveFd(closing->fd.Get());
      closing->fd.Close();
    }

    const auto weak = lifetime.Weak();
    if (closing->rpc_host) {
      closing->rpc_host->SetOnIdle({});
      closing->rpc_host->RequestShutdown();
      closing->rpc_host.reset();
      if (!weak.Alive()) return;
    }

    const std::string rpc_key = std::move(closing->rpc_session_key);
    const bool rpc_ephemeral = closing->rpc_ephemeral_session;
    closing.reset();

    std::vector<std::string> affected_keys;
    for (const auto& [k, s] : sessions) {
      if ((s->active_run.has_value() && s->active_run->client_id == cid) ||
          s->attached_client_id == cid) {
        affected_keys.push_back(k);
      }
    }
    for (const std::string& key : affected_keys) {
      if (!weak.Alive()) return;
      const auto sit = sessions.find(key);
      if (sit == sessions.end()) continue;
      ResidentSession& sess = *sit->second;
      const bool ephemeral =
          sess.ephemeral ||
          (sess.active_run.has_value() && sess.active_run->close_after_run) ||
          (rpc_ephemeral && key == rpc_key);
      sess.next_prompt_timer.Cancel();
      sess.active_run.reset();
      sess.attached_client_id.reset();
      TouchSession(sess);
      if (sess.channel->Snapshot().status ==
          pike::session::SessionStatus::kRunning) {
        (void)sess.channel->Submit(
            pike::session::SessionCommand{pike::session::InterruptRun{}});
        if (!weak.Alive()) return;
      }
      if (ephemeral) {
        if (in_session_event_key == key) {
          ScheduleDeferredEraseSession(key);
        } else {
          EraseSession(key);
          if (!weak.Alive()) return;
        }
      }
    }

    if (!weak.Alive()) return;
    ScheduleIdleSweep();
    if (shutdown_requested && clients.empty()) {
      CompleteStop();
    }
  }

  void ScheduleClientClose(std::uint64_t cid, bool abort_io) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (abort_io) {
      client.rpc_write_failed = true;
      client.framer.ClearOutbound();
      if (client.fd.Valid()) {
        (void)loop.RemoveFd(client.fd.Get());
        client.fd.Close();
      }
    }
    if (client.close_scheduled) return;
    client.close_scheduled = true;
    const auto weak = lifetime.Weak();
    client.close_timer.ScheduleAfter(
        loop, std::chrono::milliseconds{0}, [weak, cid]() {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->CloseClient(cid);
          }
        });
  }

  void MaybeFinishRpcClient(std::uint64_t cid) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (!client.rpc_passthrough) return;
    if (!client.rpc_eof_received && !client.close_after_flush) return;
    if (client.framer.HasPendingWrite()) return;
    if (client.rpc_host && !client.rpc_host->IsIdle()) return;
    ScheduleClientClose(cid, /*abort_io=*/false);
  }

  void UpdateClientInterest(ClientConn& client) {
    if (!client.fd.Valid()) return;
    const bool want_write = client.framer.HasPendingWrite();
    const bool want_read = !client.rpc_eof_received;
    const std::uint32_t mask = (want_read ? (EPOLLIN | EPOLLRDHUP) : 0U) |
                               (want_write ? EPOLLOUT : 0U);
    if (mask == client.epoll_mask) return;
    client.epoll_mask = mask;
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

  void SendRpcLine(std::uint64_t cid, std::string_view line) {
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (client.rpc_write_failed || !client.fd.Valid()) return;
    if (!client.framer.EnqueueLine(line).has_value()) {
      ScheduleClientClose(cid, /*abort_io=*/true);
      return;
    }
    const auto res = client.framer.FlushToFd(client.fd.Get());
    if (!res.has_value()) {
      ScheduleClientClose(cid, /*abort_io=*/true);
      return;
    }
    UpdateClientInterest(client);
    if (!client.framer.HasPendingWrite() &&
        (client.close_after_flush || client.rpc_eof_received)) {
      MaybeFinishRpcClient(cid);
    }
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
    if (!client.framer.HasPendingWrite()) {
      if (client.rpc_passthrough) {
        if (client.close_after_flush) {
          CloseClient(cid);
        } else if (client.rpc_eof_received) {
          MaybeFinishRpcClient(cid);
        }
      } else if (client.close_after_flush) {
        CloseClient(cid);
      }
    }
  }

  void FlushOrClosePendingClients() {
    const auto weak = lifetime.Weak();
    std::vector<std::uint64_t> ids;
    ids.reserve(clients.size());
    for (const auto& [cid, _] : clients) ids.push_back(cid);
    for (const std::uint64_t cid : ids) {
      if (!weak.Alive()) return;
      FlushClient(cid);
    }
  }

  void OnRpcClientReadEof(std::uint64_t cid) {
    const auto weak = lifetime.Weak();
    const auto it = clients.find(cid);
    if (it == clients.end()) return;
    ClientConn& client = *it->second;
    if (client.rpc_eof_received) return;

    std::string_view pending = client.framer.PendingInboundView();
    if (!pending.empty() && pending.back() == '\r') pending.remove_suffix(1);
    if (!pending.empty()) {
      const std::string trailing{pending};
      client.framer.ClearInbound();
      if (client.rpc_host) {
        client.rpc_host->HandleLine(trailing);
        if (!weak.Alive()) return;
      }
    }

    const auto it2 = clients.find(cid);
    if (it2 == clients.end()) return;
    it2->second->rpc_eof_received = true;
    UpdateClientInterest(*it2->second);
    if (it2->second->rpc_host) {
      it2->second->rpc_host->RequestShutdown();
      if (!weak.Alive()) return;
    }
    MaybeFinishRpcClient(cid);
  }

  void DispatchClientLine(std::uint64_t cid, std::string_view line) {
    const auto lit = clients.find(cid);
    if (lit == clients.end()) return;
    if (lit->second->rpc_passthrough) {
      if (lit->second->rpc_host) {
        lit->second->rpc_host->HandleLine(line);
      }
      return;
    }
    HandleRequestLine(cid, line);
  }

  void ReadClientSocket(std::uint64_t cid) {
    const auto weak = lifetime.Weak();
    std::array<char, daemon_detail::kSocketReadChunkBytes> buf{};
    for (;;) {
      const auto cur = clients.find(cid);
      if (cur == clients.end() || !cur->second->fd.Valid() ||
          cur->second->rpc_eof_received) {
        return;
      }
      const ssize_t n = ::read(cur->second->fd.Get(), buf.data(), buf.size());
      if (n > 0) {
        std::vector<std::string> lines;
        const auto feed = cur->second->framer.Feed(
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
          DispatchClientLine(cid, line);
          if (!weak.Alive() || !clients.contains(cid)) return;
        }
        continue;
      }
      if (n == 0) {
        if (cur->second->rpc_passthrough) {
          OnRpcClientReadEof(cid);
        } else {
          CloseClient(cid);
        }
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      CloseClient(cid);
      return;
    }
  }

  void OnClientEvent(std::uint64_t cid, std::uint32_t events) {
    const auto weak = lifetime.Weak();
    if (!clients.contains(cid)) return;

    if ((events & EPOLLOUT) != 0U) {
      FlushClient(cid);
      if (!weak.Alive() || !clients.contains(cid)) return;
    }
    if ((events & EPOLLIN) != 0U) {
      ReadClientSocket(cid);
      if (!weak.Alive() || !clients.contains(cid)) return;
    }
    const auto it_tail = clients.find(cid);
    if (it_tail == clients.end()) return;
    if ((events & (EPOLLERR | EPOLLHUP)) != 0U) {
      CloseClient(cid);
      return;
    }
    if ((events & EPOLLRDHUP) != 0U) {
      if (it_tail->second->rpc_passthrough) {
        OnRpcClientReadEof(cid);
      } else {
        CloseClient(cid);
      }
    }
  }

  pike::Status EnsureCapacityForNewSession() {
    const auto weak = lifetime.Weak();
    bool evicted = false;
    while (sessions.size() >= options.max_sessions) {
      std::string victim_key;
      std::uint64_t oldest_seq = std::numeric_limits<std::uint64_t>::max();
      for (const auto& [k, s] : sessions) {
        if (in_session_event_key == k) continue;
        const bool pending_ephemeral_reap =
            s->ephemeral && !s->attached_client_id.has_value() &&
            !s->active_run.has_value() && s->channel != nullptr &&
            s->channel->Snapshot().quiescent();
        if (!IsEvictable(*s) && !pending_ephemeral_reap) continue;
        if (victim_key.empty() || s->last_activity_seq < oldest_seq) {
          victim_key = k;
          oldest_seq = s->last_activity_seq;
        }
      }
      if (victim_key.empty()) {
        if (evicted) ScheduleIdleSweep();
        return pike::Fail(
            pike::ErrorCode::kBusy,
            pike::StrCat({"daemon session capacity reached (max_sessions=",
                          std::to_string(options.max_sessions),
                          "; all hosted sessions are busy, attached, or "
                          "non-quiescent)"}));
      }
      EraseSession(victim_key);
      evicted = true;
      if (!weak.Alive()) {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "daemon server stopped during session eviction");
      }
    }
    if (evicted) ScheduleIdleSweep();
    return pike::Ok();
  }

  pike::Result<ResidentSession*> OpenOrReuseSession(
      const std::string& key, const daemon_detail::DaemonRequestWire& req,
      bool ephemeral, bool& out_reused) {
    if (const auto it = sessions.find(key); it != sessions.end()) {
      out_reused = true;
      return it->second.get();
    }
    out_reused = false;
    auto opts = options.runtime;
    if (req.session_mode.has_value()) {
      PIKE_ASSIGN_OR_RETURN(
          opts.session.mode,
          daemon_detail::ParseSessionOpenMode(*req.session_mode));
      opts.session.session_arg = req.session_arg;
      opts.session.session_id = req.session_id;
      opts.session.session_dir = req.session_dir;
      opts.session.name = req.session_name;
    } else {
      opts.session =
          req.in_memory
              ? pike::session::SessionOpenSpec::InMemory()
              : pike::session::SessionOpenSpec{
                    .mode = pike::session::SessionOpenSpec::Mode::kNew};
    }
    opts.prepare_exec_catalog = false;
    opts.async_mcp_startup = true;
    if (!req.cwd.empty()) {
      opts.session.cwd = req.cwd;
      opts.resources.cwd = req.cwd;
    }
    if (!req.provider.empty()) {
      opts.provider_override = req.provider;
    }
    if (!req.model.empty()) {
      opts.model_pattern = req.model;
    }
    if (!req.models.empty()) {
      opts.model_scope_patterns = req.models;
    }
    if (req.thinking.has_value()) {
      const auto lvl = pike::ai::ParseThinkingLevel(*req.thinking);
      if (!lvl.has_value()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "invalid thinking level '" + *req.thinking + "'");
      }
      opts.thinking_level = lvl;
    }
    if (req.offline.has_value()) {
      opts.offline = opts.offline || *req.offline;
    }
    if (req.background_tasks.has_value()) {
      opts.background_tasks_enabled = *req.background_tasks;
    } else if (req.type == "daemon_attach_rpc") {
      opts.background_tasks_enabled = true;
    }
    if (req.has_runtime_flags) {
      opts.tools.tools = req.tools;
      opts.tools.exclude_tools = req.exclude_tools;
      if (req.codemode_mode.has_value()) {
        const auto parsed_cm =
            pike::tools::ParseCodemodeMode(*req.codemode_mode);
        if (!parsed_cm.has_value()) {
          return pike::Fail(
              pike::ErrorCode::kInvalidArgument,
              "invalid codemode mode '" + *req.codemode_mode + "'");
        }
        opts.tools.codemode_mode = parsed_cm;
      }
      opts.tools.no_builtin_tools = req.no_builtin_tools.value_or(false);
      opts.tools.no_tools = req.no_tools.value_or(false);
      opts.tools.no_mcp = req.no_mcp.value_or(false);
      opts.resources.project_trust_override = req.project_trust;
      opts.resources.no_context_files = req.no_context_files.value_or(false);
      opts.resources.no_skills = req.no_skills.value_or(false);
      opts.resources.no_prompt_templates =
          req.no_prompt_templates.value_or(false);
      opts.resources.no_themes = req.no_themes.value_or(false);
    }

    PIKE_TRY(EnsureCapacityForNewSession());

    const SessionCreationProfile creation{
        .canonical_cwd = {},
        .canonical_session_dir =
            req.session_dir.empty()
                ? std::string{}
                : pike::config::CanonicalizePath(req.session_dir),
        .session_arg =
            opts.session.mode == pike::session::SessionOpenSpec::Mode::kOpen
                ? req.session_arg
                : std::string{},
        .persisted = opts.session.mode !=
                     pike::session::SessionOpenSpec::Mode::kInMemory,
        .background_tasks_enabled = opts.background_tasks_enabled,
        .has_runtime_flags = req.has_runtime_flags,
        .tools = opts.tools,
        .project_trust_override = opts.resources.project_trust_override,
        .no_context_files = opts.resources.no_context_files,
        .no_skills = opts.resources.no_skills,
        .no_prompt_templates = opts.resources.no_prompt_templates,
        .no_themes = opts.resources.no_themes,
    };

    if (shared_http == nullptr) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                            pike::HttpClient::Create(loop));
      shared_http = std::make_unique<pike::HttpClient>(std::move(created_http));
    }
    opts.shared_http_client = shared_http.get();
    const auto weak = lifetime.Weak();
    PIKE_ASSIGN_OR_RETURN(auto ch, pike::frontend::SessionChannel::OpenOnLoop(
                                       loop, std::move(opts)));
    if (!weak.Alive()) {
      return pike::Fail(pike::ErrorCode::kCancelled,
                        "daemon server stopped during session open");
    }
    auto sess = std::make_unique<ResidentSession>();
    sess->key = key;
    sess->cwd = ch->Snapshot().cwd;
    sess->model = ch->Snapshot().model;
    sess->ephemeral = ephemeral;
    TouchSession(*sess);
    sess->creation = creation;
    sess->creation.canonical_cwd = pike::config::CanonicalizePath(sess->cwd);
    sess->creation.persisted = ch->Snapshot().persisted;
    sess->channel = std::move(ch);
    ResidentSession* raw = sess.get();
    sess->subscription = sess->channel->Subscribe(
        [weak, key](const pike::session::ReadModelEvent& event) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->OnSessionEvent(key, event);
          }
        });
    sessions.emplace(key, std::move(sess));
    ScheduleIdleSweep();
    return raw;
  }

  static pike::Status CheckRuntimeFlagDrift(
      const ResidentSession& sess,
      const daemon_detail::DaemonRequestWire& req) {
    const auto& c = sess.creation;
    if (req.tools != c.tools.tools) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' tool configuration mismatch (--tools)");
    }
    if (req.exclude_tools != c.tools.exclude_tools) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' tool configuration mismatch (--exclude-tools)");
    }
    std::optional<pike::tools::CodemodeMode> req_codemode_mode;
    if (req.codemode_mode.has_value()) {
      req_codemode_mode = pike::tools::ParseCodemodeMode(*req.codemode_mode);
      if (!req_codemode_mode.has_value()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "invalid codemode mode '" + *req.codemode_mode + "'");
      }
    }
    if (req_codemode_mode != c.tools.codemode_mode) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' tool configuration mismatch (--codemode-mode)");
    }
    if (req.no_builtin_tools.value_or(false) != c.tools.no_builtin_tools) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "keyed session '" + sess.key +
              "' tool configuration mismatch (--no-builtin-tools)");
    }
    if (req.no_tools.value_or(false) != c.tools.no_tools) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' tool configuration mismatch (--no-tools)");
    }
    if (req.no_mcp.value_or(false) != c.tools.no_mcp) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' MCP configuration mismatch (--no-mcp)");
    }
    if (req.project_trust != c.project_trust_override) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "keyed session '" + sess.key +
              "' Project Trust mismatch (--approve/--no-approve)");
    }
    if (req.no_context_files.value_or(false) != c.no_context_files) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "keyed session '" + sess.key +
              "' resource configuration mismatch (--no-context-files)");
    }
    if (req.no_skills.value_or(false) != c.no_skills) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' resource configuration mismatch (--no-skills)");
    }
    if (req.no_prompt_templates.value_or(false) != c.no_prompt_templates) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "keyed session '" + sess.key +
              "' resource configuration mismatch (--no-prompt-templates)");
    }
    if (req.no_themes.value_or(false) != c.no_themes) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "keyed session '" + sess.key +
                            "' resource configuration mismatch (--no-themes)");
    }
    return pike::Ok();
  }

  static bool MatchesSessionOpenTarget(const ResidentSession& sess,
                                       const pike::session::ReadModelBase& snap,
                                       std::string_view req_arg) {
    if (!snap.session_id.empty() && req_arg == snap.session_id) return true;
    if (!sess.creation.session_arg.empty() &&
        req_arg == sess.creation.session_arg) {
      return true;
    }
    if (snap.session_locator.empty()) return false;
    if (req_arg == snap.session_locator) return true;
    return req_arg.ends_with(".jsonl") &&
           pike::config::CanonicalizePath(req_arg) ==
               pike::config::CanonicalizePath(snap.session_locator);
  }

  static pike::Status CheckReuseCompatibility(
      const ResidentSession& sess, const pike::session::ReadModelBase& snap,
      const daemon_detail::DaemonRequestWire& req) {
    if (!req.cwd.empty()) {
      const std::string req_cwd = pike::config::CanonicalizePath(req.cwd);
      if (req_cwd != sess.creation.canonical_cwd) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "keyed session '" + sess.key + "' cwd mismatch (session='" +
                sess.creation.canonical_cwd + "', request='" + req_cwd + "')");
      }
    }

    if (req.session_mode.has_value()) {
      PIKE_ASSIGN_OR_RETURN(
          const auto req_mode,
          daemon_detail::ParseSessionOpenMode(*req.session_mode));
      using Mode = pike::session::SessionOpenSpec::Mode;
      if (req_mode == Mode::kFork) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "keyed session '" + sess.key +
                              "' cannot be reused with explicit --fork target");
      }
      if (req_mode == Mode::kOpen &&
          !MatchesSessionOpenTarget(sess, snap, req.session_arg)) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "keyed session '" + sess.key + "' --session target mismatch");
      }
      if (req_mode == Mode::kSessionId && req.session_id != snap.session_id) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "keyed session '" + sess.key + "' --session-id mismatch");
      }
      if (req_mode == Mode::kInMemory && snap.persisted) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "keyed session '" + sess.key +
                              "' is persisted and cannot be reused with "
                              "--no-session");
      }
    }

    if (!req.session_dir.empty()) {
      const std::string req_sdir =
          pike::config::CanonicalizePath(req.session_dir);
      const std::string sess_sdir =
          !sess.creation.canonical_session_dir.empty()
              ? sess.creation.canonical_session_dir
          : !sess.channel->SessionDir().empty()
              ? pike::config::CanonicalizePath(sess.channel->SessionDir())
              : std::string{};
      if (req_sdir != sess_sdir) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "keyed session '" + sess.key + "' --session-dir mismatch");
      }
    }

    const std::optional<bool> req_background_tasks =
        req.background_tasks.has_value()
            ? req.background_tasks
            : (req.type == "daemon_attach_rpc" ? std::optional<bool>{true}
                                               : std::nullopt);
    if (req_background_tasks.has_value() &&
        *req_background_tasks != sess.creation.background_tasks_enabled) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "keyed session '" + sess.key +
              "' tool exposure mismatch (background tasks enabled=" +
              (sess.creation.background_tasks_enabled ? "true" : "false") +
              ", request=" + (*req_background_tasks ? "true" : "false") + ")");
    }

    if (req.has_runtime_flags) {
      PIKE_TRY(CheckRuntimeFlagDrift(sess, req));
    }
    return pike::Ok();
  }

  pike::Status ValidateAndApplyReuse(
      const std::string& key, const daemon_detail::DaemonRequestWire& req) {
    const auto weak = lifetime.Weak();
    auto lookup = [&]() -> ResidentSession* {
      const auto it = sessions.find(key);
      return it != sessions.end() ? it->second.get() : nullptr;
    };
    ResidentSession* sess = lookup();
    if (sess == nullptr) {
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "session '" + key + "' no longer exists");
    }
    if (sess->active_run.has_value() || sess->attached_client_id.has_value() ||
        sess->channel->Snapshot().status ==
            pike::session::SessionStatus::kRunning) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "session '" + sess->key +
                            "' is busy (already attached to another client)");
    }

    const auto snap = sess->channel->Snapshot();
    PIKE_TRY(CheckReuseCompatibility(*sess, snap, req));

    std::optional<pike::ai::ThinkingLevel> parsed_thinking;
    if (req.thinking.has_value()) {
      parsed_thinking = pike::ai::ParseThinkingLevel(*req.thinking);
      if (!parsed_thinking.has_value()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "invalid thinking level '" + *req.thinking + "'");
      }
    }

    std::optional<pike::ai::ThinkingLevel> thinking_to_apply = parsed_thinking;
    if (!req.model.empty()) {
      std::string pattern = req.model;
      if (!req.provider.empty() && pattern.find('/') == std::string::npos) {
        pattern = req.provider + "/" + pattern;
      }
      PIKE_ASSIGN_OR_RETURN(const pike::ai::ResolvedSelection sel,
                            sess->channel->Models().Catalog().ResolveSelection(
                                pike::ai::SelectionSpec{
                                    .model_pattern = pattern,
                                    .explicit_thinking = parsed_thinking,
                                    .provider_hint = req.provider,
                                }));
      thinking_to_apply = sel.thinking_level;
      if (!sel.model_key.empty()) {
        const auto switched = sess->channel->SwitchModel(sel.model_key);
        if (!weak.Alive()) {
          return pike::Fail(pike::ErrorCode::kCancelled,
                            "daemon server stopped during model switch");
        }
        PIKE_TRY(switched);
        sess = lookup();
        if (sess == nullptr) {
          return pike::Fail(pike::ErrorCode::kNotFound,
                            "session '" + key + "' closed during model switch");
        }
        sess->model = sess->channel->Snapshot().model;
      }
    }

    if (thinking_to_apply.has_value()) {
      const auto set_thinking =
          sess->channel->Submit(pike::session::SessionCommand{
              pike::session::SetThinkingLevel{.level = *thinking_to_apply}});
      if (!weak.Alive()) {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "daemon server stopped during thinking update");
      }
      PIKE_TRY(set_thinking);
      sess = lookup();
      if (sess == nullptr) {
        return pike::Fail(
            pike::ErrorCode::kNotFound,
            "session '" + key + "' closed during thinking update");
      }
    }

    if (!req.session_name.empty() && req.session_name != snap.session_name) {
      const auto set_name = sess->channel->Submit(pike::session::SessionCommand{
          pike::session::SetSessionName{.name = req.session_name}});
      if (!weak.Alive()) {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "daemon server stopped during session rename");
      }
      PIKE_TRY(set_name);
    }
    return pike::Ok();
  }

  void SubmitNextBatchPrompt(const std::string& key) {
    const auto weak = lifetime.Weak();
    const auto it = sessions.find(key);
    if (it == sessions.end()) return;
    ResidentSession& sess = *it->second;
    if (!sess.active_run.has_value()) return;
    if (sess.active_run->next_prompt_index >= sess.active_run->prompts.size()) {
      return;
    }
    const std::string prompt =
        sess.active_run->prompts[sess.active_run->next_prompt_index++];
    const auto submitted = sess.channel->Submit(pike::session::SessionCommand{
        pike::session::SubmitPrompt{.prompt = prompt, .reject_if_busy = true}});
    if (!weak.Alive()) return;
    if (!submitted.has_value()) {
      const auto it2 = sessions.find(key);
      if (it2 == sessions.end()) return;
      auto& active = it2->second->active_run;
      if (!active.has_value()) return;
      PendingRun run = std::move(*active);
      active.reset();
      it2->second->attached_client_id.reset();
      TouchSession(*it2->second);
      SendLine(run.client_id,
               daemon_detail::MakeErrorResponse(run.request_id, "daemon_run",
                                                submitted.error().Format()));
      if (!weak.Alive()) return;
      if (run.close_after_run) {
        EraseSession(key);
        if (!weak.Alive()) return;
      }
      ScheduleIdleSweep();
    }
  }

  void OnSessionEvent(const std::string& key,
                      const pike::session::ReadModelEvent& event) {
    const auto weak = lifetime.Weak();
    const std::string prev_event_key = in_session_event_key;
    in_session_event_key = key;
    auto restore_event_key = [&]() {
      if (weak.Alive()) in_session_event_key = prev_event_key;
    };
    auto lookup = [&]() -> ResidentSession* {
      const auto it = sessions.find(key);
      return it != sessions.end() ? it->second.get() : nullptr;
    };
    ResidentSession* sess = lookup();
    if (sess == nullptr) {
      restore_event_key();
      return;
    }
    const bool is_patch =
        std::holds_alternative<pike::session::ReadModelPatch>(event);
    if (is_patch) {
      TouchSession(*sess);
    }
    if (!sess->active_run.has_value()) {
      restore_event_key();
      if (is_patch) {
        ScheduleIdleSweep();
      }
      return;
    }
    const std::uint64_t run_client_id = sess->active_run->client_id;

    if (sess->active_run->stream_events) {
      std::vector<std::string> lines;
      sess->active_run->emitter.OnEvent(event, sess->channel->Snapshot(), lines,
                                        sess->channel->Models().Catalog());
      for (const std::string& line : lines) {
        SendLine(run_client_id, line);
        if (!weak.Alive()) return;
        sess = lookup();
        if (sess == nullptr || !sess->active_run.has_value() ||
            sess->active_run->client_id != run_client_id) {
          restore_event_key();
          return;
        }
      }
    }

    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      restore_event_key();
      return;
    }
    if (std::holds_alternative<pike::session::PromptAdmitted>(patch->payload)) {
      sess->active_run->text.clear();
      restore_event_key();
      return;
    }
    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* turn = std::get_if<pike::session::AssistantTurnRecord>(
              &appended->record)) {
        ++sess->active_run->turns;
        sess->active_run->text = turn->text;
        if (turn->usage) {
          daemon_detail::AddUsage(sess->active_run->usage, *turn->usage);
        }
      }
      restore_event_key();
      return;
    }
    const auto* finished =
        std::get_if<pike::session::RunFinished>(&patch->payload);
    if (finished == nullptr) {
      restore_event_key();
      return;
    }

    sess->active_run->finish_reason = finished->finish_reason;
    if (finished->outcome == pike::session::RunOutcome::kCompleted &&
        sess->active_run->next_prompt_index <
            sess->active_run->prompts.size()) {
      sess->next_prompt_timer.ScheduleAfter(
          loop, std::chrono::milliseconds{0}, [weak, key]() {
            if (Impl* self = weak.Get(); self != nullptr) {
              self->SubmitNextBatchPrompt(key);
            }
          });
      restore_event_key();
      return;
    }

    PendingRun run = std::move(*sess->active_run);
    sess->active_run.reset();
    sess->attached_client_id.reset();
    TouchSession(*sess);
    const auto snap = sess->channel->Snapshot();
    const std::string_view status =
        finished->outcome == pike::session::RunOutcome::kCompleted ? "completed"
        : finished->outcome == pike::session::RunOutcome::kAborted ? "aborted"
                                                                   : "error";
    std::string error_text = finished->error_message;
    if (finished->outcome == pike::session::RunOutcome::kError) {
      if (const auto last_err = sess->channel->LastRunError()) {
        error_text = pike::FormatError(*last_err);
      } else if (!finished->error_code.empty()) {
        error_text = pike::StrCat(
            {"Error[", finished->error_code, "]: ", finished->error_message});
      }
    }
    const std::string resp = daemon_detail::MakeOkResponse(
        run.request_id, "daemon_run", [&](pike::json::Writer& w) {
          w.Field("key", run.session_key);
          w.Field("session_id", snap.session_id);
          w.Field("status", status);
          w.Field("finish_reason",
                  daemon_detail::FinishReasonName(run.finish_reason));
          w.Field("turns", run.turns);
          w.Field("text", run.text);
          w.Key("usage");
          pike::session::WriteTokenUsageJson(w, run.usage, true);
          if (!error_text.empty()) {
            w.Field("error", error_text);
          }
          if (!finished->error_code.empty()) {
            w.Field("error_code", finished->error_code);
          }
          if (!run.stream_events && !run.warnings.empty()) {
            w.StrArrayField("warnings", run.warnings);
          }
        });
    SendLine(run.client_id, resp);
    if (!weak.Alive()) return;
    restore_event_key();
    if (run.close_after_run) {
      // Defer destruction until after SessionChannel finishes emitting this
      // subscriber callback so the emitting channel is never torn down
      // mid-dispatch.
      ScheduleDeferredEraseSession(key);
    }
    ScheduleIdleSweep();
  }

  void HandleCloseSession(std::uint64_t cid,
                          const daemon_detail::DaemonRequestWire& req) {
    const auto it = sessions.find(req.key);
    if (it == sessions.end()) {
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, "daemon_close_session",
                        "unknown daemon session key '" + req.key + "'"));
      return;
    }
    if ((it->second->active_run.has_value() ||
         it->second->attached_client_id.has_value()) &&
        !req.force) {
      SendLine(cid,
               daemon_detail::MakeErrorResponse(
                   req.id, "daemon_close_session",
                   "session '" + req.key +
                       "' has a run in flight (pass force: true to abort)"));
      return;
    }
    const auto weak = lifetime.Weak();
    if (it->second->attached_client_id.has_value() &&
        !it->second->active_run.has_value()) {
      // Attached RPC client holds a reference to this SessionChannel; close it
      // before erasing the session to guarantee RAII safety.
      const std::uint64_t attached_cid = *it->second->attached_client_id;
      CloseClient(attached_cid);
      if (!weak.Alive()) return;
    }
    if (const auto it_run = sessions.find(req.key);
        it_run != sessions.end() && it_run->second->active_run.has_value()) {
      (void)it_run->second->channel->Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      if (!weak.Alive()) return;
    }
    if (const auto it2 = sessions.find(req.key); it2 != sessions.end()) {
      auto& active = it2->second->active_run;
      if (active.has_value()) {
        PendingRun run = std::move(*active);
        active.reset();
        it2->second->attached_client_id.reset();
        const auto snap = it2->second->channel->Snapshot();
        SendLine(run.client_id,
                 daemon_detail::MakeOkResponse(
                     run.request_id, "daemon_run", [&](pike::json::Writer& w) {
                       w.Field("key", run.session_key);
                       w.Field("session_id", snap.session_id);
                       w.Field("status", "aborted");
                       w.Field("finish_reason", "stop");
                       w.Field("turns", run.turns);
                       w.Field("text", run.text);
                       w.Key("usage");
                       pike::session::WriteTokenUsageJson(w, run.usage, true);
                       w.Field("error", "Request aborted");
                     }));
        if (!weak.Alive()) return;
      }
      EraseSession(req.key);
      if (!weak.Alive()) return;
      ScheduleIdleSweep();
    }
    SendLine(cid, daemon_detail::MakeOkResponse(
                      req.id, "daemon_close_session",
                      [&](pike::json::Writer& w) { w.Field("key", req.key); }));
  }

  struct AcquiredSession {
    std::string key{};
    bool ephemeral{false};
    bool reused{false};
    std::vector<std::string> warnings{};
  };

  std::optional<AcquiredSession> AcquireSessionForClient(
      std::uint64_t cid, const daemon_detail::DaemonRequestWire& req,
      std::string_view command) {
    const auto weak = lifetime.Weak();
    if (!clients.contains(cid)) return std::nullopt;
    const bool ephemeral = req.key.empty();
    const std::string key =
        ephemeral ? ("__ephemeral_" + std::to_string(++next_ephemeral_id))
                  : req.key;
    bool reused = false;
    auto sess = OpenOrReuseSession(key, req, ephemeral, reused);
    if (!weak.Alive()) return std::nullopt;
    if (!sess.has_value()) {
      const std::string_view phase = sess.error().code == pike::ErrorCode::kBusy
                                         ? std::string_view{}
                                         : std::string_view{"startup"};
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, command, sess.error().Format(), phase));
      return std::nullopt;
    }
    if (reused) {
      const auto v = ValidateAndApplyReuse(key, req);
      if (!weak.Alive()) return std::nullopt;
      if (!v.has_value()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(req.id, command,
                                                       v.error().Format()));
        return std::nullopt;
      }
    }
    const auto sit = sessions.find(key);
    if (sit == sessions.end()) {
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, command,
                        "session '" + key + "' closed before attach"));
      return std::nullopt;
    }
    if (!clients.contains(cid)) {
      if (ephemeral) {
        EraseSession(key);
        if (weak.Alive()) ScheduleIdleSweep();
      }
      return std::nullopt;
    }
    if (sit->second->active_run.has_value() ||
        sit->second->attached_client_id.has_value() ||
        sit->second->channel->Snapshot().status ==
            pike::session::SessionStatus::kRunning) {
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, command,
                        "session '" + key +
                            "' is busy (already attached to another client)"));
      return std::nullopt;
    }
    AcquiredSession out{
        .key = key,
        .ephemeral = ephemeral,
        .reused = reused,
    };
    if (!reused) {
      out.warnings =
          daemon_detail::CollectStartupWarnings(*sit->second->channel);
    }
    return out;
  }

  void HandleDaemonRun(std::uint64_t cid,
                       const daemon_detail::DaemonRequestWire& req) {
    std::vector<std::string> batch_prompts = req.prompts;
    if (batch_prompts.empty() && !req.prompt.empty()) {
      batch_prompts.push_back(req.prompt);
    }
    if (batch_prompts.empty()) {
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, "daemon_run",
                        "daemon_run requires non-empty 'prompt' or 'prompts'"));
      return;
    }
    auto acquired = AcquireSessionForClient(cid, req, "daemon_run");
    if (!acquired.has_value()) return;
    const std::string key = std::move(acquired->key);
    const bool ephemeral = acquired->ephemeral;
    std::vector<std::string> warnings = std::move(acquired->warnings);

    const auto weak = lifetime.Weak();
    if (req.stream_events) {
      for (const std::string& w : warnings) {
        SendLine(cid, daemon_detail::MakeWarningLine(w));
        if (!weak.Alive()) return;
        if (!clients.contains(cid)) {
          if (ephemeral) {
            EraseSession(key);
            if (!weak.Alive()) return;
            ScheduleIdleSweep();
          }
          return;
        }
      }
      const auto sit = sessions.find(key);
      if (sit == sessions.end()) return;
      const auto snap = sit->second->channel->Snapshot();
      if (snap.persisted) {
        SendLine(cid, pike::session::EncodeSessionHeaderJson(
                          snap.session_id, snap.session_timestamp, snap.cwd,
                          snap.parent_session));
        if (!weak.Alive()) return;
        if (!clients.contains(cid)) {
          if (ephemeral) {
            EraseSession(key);
            if (!weak.Alive()) return;
            ScheduleIdleSweep();
          }
          return;
        }
      }
    }

    const auto sit = sessions.find(key);
    if (sit == sessions.end() || !clients.contains(cid)) return;

    std::vector<pike::ai::ImageBlock> first_images;
    first_images.reserve(req.images.size());
    for (const auto& img : req.images) {
      first_images.push_back({.data = img.data, .mime_type = img.mime_type});
    }
    const std::string first_prompt = batch_prompts[0];
    ResidentSession& sess = *sit->second;
    sess.attached_client_id = cid;
    TouchSession(sess);
    sess.active_run = PendingRun{
        .client_id = cid,
        .request_id = req.id,
        .session_key = key,
        .close_after_run = ephemeral,
        .stream_events = req.stream_events,
        .prompts = std::move(batch_prompts),
        .next_prompt_index = 1U,
        .warnings = std::move(warnings),
    };
    ScheduleIdleSweep();
    const auto submitted = sess.channel->Submit(pike::session::SessionCommand{
        pike::session::SubmitPrompt{.prompt = first_prompt,
                                    .images = std::move(first_images),
                                    .reject_if_busy = true}});
    if (!weak.Alive()) return;
    if (!submitted.has_value()) {
      if (const auto post_sit = sessions.find(key);
          post_sit != sessions.end()) {
        post_sit->second->active_run.reset();
        post_sit->second->attached_client_id.reset();
        if (ephemeral) {
          EraseSession(key);
          if (!weak.Alive()) return;
        } else {
          TouchSession(*post_sit->second);
        }
      }
      ScheduleIdleSweep();
      SendLine(cid, daemon_detail::MakeErrorResponse(
                        req.id, "daemon_run", submitted.error().Format()));
    }
  }

  void HandleDaemonAttachRpc(std::uint64_t cid,
                             const daemon_detail::DaemonRequestWire& req) {
    auto acquired = AcquireSessionForClient(cid, req, "daemon_attach_rpc");
    if (!acquired.has_value()) return;
    const std::string key = std::move(acquired->key);
    const bool ephemeral = acquired->ephemeral;
    const bool reused = acquired->reused;
    const std::vector<std::string> warnings = std::move(acquired->warnings);

    const auto client_it = clients.find(cid);
    const auto sess_it = sessions.find(key);
    if (client_it == clients.end() || sess_it == sessions.end()) return;

    // Upgrade the client framer to unbounded RPC limits (matching local
    // ReactorLineWriter so large `get_messages` responses never truncate or
    // drop under backpressure) while preserving any pipelined buffered bytes.
    ClientConn& client = *client_it->second;
    const std::string leftover_in{client.framer.PendingInboundView()};
    const std::string leftover_out{client.framer.PendingWriteView()};
    client.framer = pike::PipeFramer{pike::PipeFramerLimits{
        .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
        .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
        .skip_empty_lines = true,
    }};
    if (!leftover_in.empty()) {
      (void)client.framer.Feed(leftover_in, [](std::string_view) {});
    }
    if (!leftover_out.empty()) {
      std::string_view rem = leftover_out;
      while (!rem.empty()) {
        const std::size_t nl = rem.find('\n');
        if (nl == std::string_view::npos) {
          (void)client.framer.EnqueueLine(rem);
          break;
        }
        (void)client.framer.EnqueueLine(rem.substr(0, nl));
        rem.remove_prefix(nl + 1U);
      }
    }

    ResidentSession& sess = *sess_it->second;
    sess.attached_client_id = cid;
    TouchSession(sess);
    ScheduleIdleSweep();
    client.rpc_passthrough = true;
    client.rpc_ephemeral_session = ephemeral;
    client.rpc_session_key = key;

    const auto snap = sess.channel->Snapshot();
    const std::string ack = daemon_detail::MakeOkResponse(
        req.id, "daemon_attach_rpc", [&](pike::json::Writer& w) {
          w.Field("key", key);
          w.Field("session_id", snap.session_id);
          w.Field("cwd", snap.cwd);
          w.Field("model", snap.model);
          w.Field("reused", reused);
          if (!warnings.empty()) {
            w.StrArrayField("warnings", warnings);
          }
        });
    const auto weak = lifetime.Weak();
    SendLine(cid, ack);
    if (!weak.Alive()) return;
    const auto post_it = clients.find(cid);
    const auto post_sess = sessions.find(key);
    if (post_it == clients.end() || post_sess == sessions.end()) return;

    post_it->second->rpc_host = std::make_unique<RpcSessionHost>(
        *post_sess->second->channel, [weak, cid](std::string_view out_line) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->SendRpcLine(cid, out_line);
          }
        });
    post_it->second->rpc_host->SetOnIdle([weak, cid]() {
      if (Impl* self = weak.Get(); self != nullptr) {
        self->MaybeFinishRpcClient(cid);
      }
    });
    post_it->second->rpc_host->Start();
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
                          w.Field("agent_dir", resolved_agent_dir);
                          w.Field("idle_ttl_ms", static_cast<std::int64_t>(
                                                     options.idle_ttl.count()));
                          w.Field("max_sessions", options.max_sessions);
                        }));
      return;
    }

    if (req.type == "daemon_list_sessions") {
      SendLine(
          cid,
          daemon_detail::MakeOkResponse(
              req.id, "daemon_list_sessions", [&](pike::json::Writer& w) {
                w.BeginArray("sessions");
                for (const auto& [k, s] : sessions) {
                  if (s->channel->Snapshot().has_deferred_prefix) {
                    (void)s->channel->EnsureFullHistoryLoaded();
                  }
                  const auto snap = s->channel->Snapshot();
                  const auto idle_ms = std::max<std::int64_t>(
                      0, std::chrono::duration_cast<std::chrono::milliseconds>(
                             pike::EventLoop::Now() - s->last_activity_at)
                             .count());
                  w.BeginObject();
                  w.Field("key", k);
                  w.Field("session_id", snap.session_id);
                  w.Field("cwd", snap.cwd);
                  w.Field("model", snap.model);
                  w.Field(
                      "is_streaming",
                      snap.status == pike::session::SessionStatus::kRunning);
                  w.Field("attached", s->attached_client_id.has_value());
                  w.Field("quiescent", snap.quiescent());
                  w.Field("idle_ms", idle_ms);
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
      const auto weak = lifetime.Weak();
      bool reused = false;
      auto sess = OpenOrReuseSession(req.key, req, /*ephemeral=*/false, reused);
      if (!weak.Alive()) return;
      if (!sess.has_value()) {
        SendLine(cid,
                 daemon_detail::MakeErrorResponse(req.id, "daemon_open_session",
                                                  sess.error().Format()));
        return;
      }
      if (reused) {
        const auto v = ValidateAndApplyReuse(req.key, req);
        if (!weak.Alive()) return;
        if (!v.has_value()) {
          SendLine(cid, daemon_detail::MakeErrorResponse(
                            req.id, "daemon_open_session", v.error().Format()));
          return;
        }
      }
      const auto sit = sessions.find(req.key);
      if (sit == sessions.end()) {
        SendLine(cid, daemon_detail::MakeErrorResponse(
                          req.id, "daemon_open_session",
                          "session '" + req.key + "' closed before open"));
        return;
      }
      if (reused) {
        TouchSession(*sit->second);
      }
      ScheduleIdleSweep();
      const auto snap = sit->second->channel->Snapshot();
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
      HandleCloseSession(cid, req);
      return;
    }

    if (req.type == "daemon_run") {
      HandleDaemonRun(cid, req);
      return;
    }

    if (req.type == "daemon_attach_rpc") {
      HandleDaemonAttachRpc(cid, req);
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
  std::string resolved_agent_dir{};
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
  std::uint64_t next_activity_seq{0};
  std::uint64_t requests_handled{0};
  std::string in_session_event_key{};
  std::optional<pike::EventLoop::Deadline> idle_sweep_deadline{};
  // Declared in strict RAII teardown order (reverse destruction):
  // idle_sweep_timer -> clients -> sessions -> shared_http.
  std::unique_ptr<pike::HttpClient> shared_http{};
  std::unordered_map<std::string, std::unique_ptr<ResidentSession>> sessions{};
  std::unordered_map<std::uint64_t, std::unique_ptr<ClientConn>> clients{};
  pike::ScopedLoopTimer idle_sweep_timer{};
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

namespace daemon_detail {

pike::Result<pike::UniqueFd> ConnectAndVerifyDaemonProfile(
    pike::EventLoop& loop, std::string_view socket_path,
    std::string_view config_dir_override) {
  PIKE_ASSIGN_OR_RETURN(
      pike::UniqueFd fd,
      ConnectUnixSocket(loop, socket_path,
                        pike::EventLoop::Now() + std::chrono::seconds{2}));
  PIKE_ASSIGN_OR_RETURN(
      const std::string ping_res,
      SendOneLineOnConnectedFd(
          loop, fd.Get(), R"({"id":"ping","type":"daemon_ping"})",
          pike::EventLoop::Now() + std::chrono::seconds{5}));
  const auto ping_doc = pike::json::ParseDoc(ping_res);
  if (!ping_doc.has_value() || !ping_doc->Root().IsObject() ||
      !ping_doc->Root().GetBool("success").value_or(false)) {
    return pike::Fail(pike::ErrorCode::kIoError, "pike daemon ping failed");
  }
  const std::string daemon_agent_raw{
      ping_doc->Root().Find("data").GetString("agent_dir").value_or("")};
  const std::string daemon_agent_dir =
      daemon_agent_raw.empty()
          ? std::string{}
          : pike::config::CanonicalizePath(daemon_agent_raw);
  const std::string client_agent_dir =
      ResolveCurrentAgentDir(config_dir_override);
  if (daemon_agent_dir.empty() || daemon_agent_dir != client_agent_dir) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        pike::StrCat({"pike daemon profile mismatch (daemon agent_dir='",
                      daemon_agent_dir, "', client agent_dir='",
                      client_agent_dir, "')"}));
  }
  return fd;
}

class PrintDaemonStreamClient {
 public:
  PrintDaemonStreamClient(pike::EventLoop& l, pike::UniqueFd sock_fd,
                          bool json_output)
      : loop_(l), fd_(std::move(sock_fd)), json_mode_(json_output) {}

  int Run(std::string_view req_json) {
    if (json_mode_) {
      if (const auto nb = EnableNonBlockingStdout(STDOUT_FILENO);
          !nb.has_value()) {
        detail::EmitErr("Error: failed to initialize stdout: " +
                        nb.error().message);
        return 1;
      }
    }
    if (const auto enq = sock_framer_.EnqueueLine(req_json); !enq.has_value()) {
      detail::EmitErr("Error: " + enq.error().message);
      return 1;
    }

    op_ = loop_.CreateOp();
    ScopedSignalFd sig_guard{loop_};
    if (const auto sig_st = sig_guard.Install([this](int signo) {
          caught_signal_ = signo;
          CloseSocket();
          loop_.Complete(op_);
        });
        !sig_st.has_value()) {
      detail::EmitErr("Error: " + sig_st.error().message);
      return 1;
    }

    const auto reg_sock = loop_.RegisterFd(
        fd_.Get(), EPOLLIN | EPOLLOUT | EPOLLRDHUP,
        [this](std::uint32_t events) { OnSocketEvent(events); });
    if (!reg_sock.has_value()) {
      detail::EmitErr("Error: " + reg_sock.error().message);
      return 1;
    }

    FlushSocketOut();
    if (!IsDone()) {
      const pike::Status wait =
          loop_.RunUntil(op_, pike::EventLoop::Now() + std::chrono::hours{24});
      if (!wait.has_value() && !IsDone()) {
        io_err_ = wait.error();
      }
    }
    CloseSocket();
    sig_guard.Close();
    DrainStdout();
    return FinishExitCode();
  }

 private:
  [[nodiscard]] bool IsDone() const noexcept {
    return final_response_.has_value() || io_err_.has_value() ||
           caught_signal_ != 0 || stdout_write_failed_;
  }

  void CloseSocket() noexcept {
    if (fd_.Valid()) {
      (void)loop_.RemoveFd(fd_.Get());
      fd_.Close();
    }
  }

  void DisarmStdoutWatch() noexcept {
    if (stdout_watch_armed_) {
      (void)loop_.RemoveFd(STDOUT_FILENO);
      stdout_watch_armed_ = false;
    }
  }

  void FailIo(pike::Error err) {
    if (!io_err_.has_value()) io_err_ = std::move(err);
    loop_.Complete(op_);
  }

  void FailStdout(std::string_view msg) {
    stdout_write_failed_ = true;
    stdout_framer_.ClearOutbound();
    DisarmStdoutWatch();
    detail::EmitErr(pike::StrCat({"Error: failed to write stdout: ", msg}));
    CloseSocket();
    loop_.Complete(op_);
  }

  void FlushStdout() {
    if (!json_mode_ || stdout_write_failed_ ||
        !stdout_framer_.HasPendingWrite()) {
      return;
    }
    const auto res = stdout_framer_.FlushToFd(STDOUT_FILENO);
    if (!res.has_value()) {
      FailStdout(res.error().message);
      return;
    }
    if (*res) {
      DisarmStdoutWatch();
      return;
    }
    if (!stdout_watch_armed_) {
      const auto reg =
          loop_.RegisterFd(STDOUT_FILENO, EPOLLOUT | EPOLLERR | EPOLLHUP,
                           [this](std::uint32_t ev) {
                             if ((ev & EPOLLERR) != 0U) {
                               FailStdout("stream error");
                               return;
                             }
                             FlushStdout();
                           });
      if (!reg.has_value()) {
        FailStdout(reg.error().message);
        return;
      }
      stdout_watch_armed_ = true;
    }
  }

  void FlushSocketOut() {
    if (!fd_.Valid() || !sock_framer_.HasPendingWrite()) return;
    const auto res = sock_framer_.FlushToFd(fd_.Get());
    if (!res.has_value()) {
      FailIo(res.error());
      return;
    }
    if (!sock_framer_.HasPendingWrite() && sock_write_armed_) {
      sock_write_armed_ = false;
      (void)loop_.ModifyFd(fd_.Get(), EPOLLIN | EPOLLRDHUP);
    }
  }

  void HandleDaemonLine(std::string_view line) {
    if (IsDone()) return;
    const auto doc = pike::json::ParseDoc(line);
    if (doc.has_value() && doc->Root().IsObject()) {
      const auto type = doc->Root().GetString("type");
      if (type == "response" &&
          doc->Root().GetString("command") == "daemon_run") {
        final_response_ = std::string{line};
        loop_.Complete(op_);
        return;
      }
      if (type == "daemon_warning") {
        if (const auto msg = doc->Root().GetString("message");
            msg.has_value() && !msg->empty()) {
          detail::EmitErr(pike::StrCat({"Warning: ", *msg}));
        }
        return;
      }
    }
    if (json_mode_) {
      if (const auto enq = stdout_framer_.EnqueueLine(line); !enq.has_value()) {
        FailStdout(enq.error().message);
        return;
      }
      FlushStdout();
    }
  }

  void OnSocketEvent(std::uint32_t events) {
    if (IsDone()) return;
    if ((events & EPOLLOUT) != 0U) {
      FlushSocketOut();
      if (IsDone()) return;
    }
    if ((events & EPOLLIN) != 0U && fd_.Valid()) {
      ReadSocketLoop();
      if (IsDone()) return;
    }
    if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U && !IsDone()) {
      FailIo(pike::MakeError(
          pike::ErrorCode::kIoError,
          "pike daemon closed connection before completing run"));
    }
  }

  void ReadSocketLoop() {
    std::array<char, kSocketReadChunkBytes> buf{};
    for (;;) {
      const ssize_t n = ::read(fd_.Get(), buf.data(), buf.size());
      if (n > 0) {
        const auto feed = sock_framer_.Feed(
            std::string_view{buf.data(), static_cast<std::size_t>(n)},
            [this](std::string_view line) { HandleDaemonLine(line); });
        if (!feed.has_value()) {
          FailIo(feed.error());
          return;
        }
        if (IsDone()) return;
        continue;
      }
      if (n == 0) {
        FailIo(pike::MakeError(
            pike::ErrorCode::kIoError,
            "pike daemon closed connection before completing run"));
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      FailIo(pike::MakeError(pike::ErrorCode::kIoError,
                             std::string{"read() from daemon socket failed: "} +
                                 std::strerror(errno)));
      return;
    }
  }

  void DrainStdout() {
    DisarmStdoutWatch();
    if (!json_mode_ || !stdout_framer_.HasPendingWrite() ||
        stdout_write_failed_ || caught_signal_ != 0) {
      return;
    }
    const pike::OpId drain_op = loop_.CreateOp();
    const auto dreg = loop_.RegisterFd(
        STDOUT_FILENO, EPOLLOUT | EPOLLERR | EPOLLHUP,
        [this, drain_op](std::uint32_t ev) {
          if ((ev & EPOLLERR) != 0U) {
            stdout_write_failed_ = true;
            loop_.Complete(drain_op);
            return;
          }
          const auto fl = stdout_framer_.FlushToFd(STDOUT_FILENO);
          if (!fl.has_value()) {
            stdout_write_failed_ = true;
            detail::EmitErr("Error: failed to write stdout: " +
                            fl.error().message);
            loop_.Complete(drain_op);
            return;
          }
          if (*fl) loop_.Complete(drain_op);
        });
    if (!dreg.has_value()) {
      stdout_write_failed_ = true;
      return;
    }
    const auto drained = loop_.RunUntil(
        drain_op, pike::EventLoop::Now() + std::chrono::seconds{30});
    (void)loop_.RemoveFd(STDOUT_FILENO);
    if (!drained.has_value()) stdout_write_failed_ = true;
  }

  [[nodiscard]] int FinishExitCode() const {
    if (caught_signal_ != 0) return 128 + caught_signal_;
    if (stdout_write_failed_) return 1;
    if (io_err_.has_value()) {
      detail::EmitErr(pike::FormatError(*io_err_));
      return 1;
    }
    if (!final_response_.has_value()) {
      detail::EmitErr("Error: pike daemon returned no response");
      return 1;
    }
    return InterpretDaemonRunResponse(*final_response_, json_mode_);
  }

  static int InterpretDaemonRunResponse(std::string_view response_json,
                                        bool json_mode) {
    const auto doc = pike::json::ParseDoc(response_json);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      detail::EmitErr("Error: invalid JSON response from pike daemon");
      return 1;
    }
    const auto root = doc->Root();
    if (!root.GetBool("success").value_or(false)) {
      detail::EmitErr(std::string{
          root.GetString("error").value_or("daemon request failed")});
      return root.GetString("error_phase") == "startup" ? 2 : 1;
    }
    const auto data = root.Find("data");
    if (const auto warns = data.Find("warnings"); warns.IsArray()) {
      for (auto it = warns.ArrayIter(); it.Next();) {
        if (const auto s = it.Value().AsString();
            s.has_value() && !s->empty()) {
          detail::EmitErr(pike::StrCat({"Warning: ", *s}));
        }
      }
    }
    const std::string_view status = data.GetString("status").value_or("error");
    const std::string_view finish_reason =
        data.GetString("finish_reason").value_or("stop");
    if (status == "aborted") {
      const std::string_view err = data.GetString("error").value_or("");
      detail::EmitErr(err.empty() ? std::string_view{"Request aborted"} : err);
      return 1;
    }
    if (status != "completed") {
      const std::string_view err = data.GetString("error").value_or("");
      const std::string_view code =
          data.GetString("error_code").value_or("Internal");
      detail::EmitErr(!err.empty()
                          ? err
                          : std::string_view{pike::StrCat(
                                {"Error[", code, "]: prompt run failed"})});
      return 1;
    }
    if (json_mode) {
      return finish_reason == "length" ? 1 : 0;
    }
    if (const auto text = data.GetString("text");
        text.has_value() && !text->empty()) {
      detail::EmitOut(*text);
      std::fflush(stdout);
    }
    if (finish_reason == "length") {
      detail::EmitErr(
          "Warning: response truncated: the model reached its output token "
          "limit (finish reason: length)");
      return 1;
    }
    return 0;
  }

  pike::EventLoop& loop_;
  pike::UniqueFd fd_{};
  bool json_mode_{false};
  pike::OpId op_{0};
  pike::PipeFramer stdout_framer_{pike::PipeFramerLimits{
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
  }};
  pike::PipeFramer sock_framer_{pike::PipeFramerLimits{
      .max_inbound_line_bytes = kMaxDaemonOutboundBytes,
      .max_outbound_bytes = kMaxDaemonOutboundBytes,
      .skip_empty_lines = true,
  }};
  bool stdout_watch_armed_{false};
  bool stdout_write_failed_{false};
  bool sock_write_armed_{true};
  int caught_signal_{0};
  std::optional<std::string> final_response_{};
  std::optional<pike::Error> io_err_{};
};

constexpr std::size_t kBridgeHighWaterBytes = std::size_t{256} * 1024U;
constexpr std::size_t kBridgeLowWaterBytes = std::size_t{64} * 1024U;

class ByteQueue {
 public:
  void Append(std::string_view data) {
    if (data.empty()) return;
    if (offset_ > 0U && offset_ == buf_.size()) {
      buf_.clear();
      offset_ = 0U;
    }
    buf_.append(data);
  }

  [[nodiscard]] std::size_t PendingBytes() const noexcept {
    return buf_.size() - offset_;
  }

  [[nodiscard]] bool Empty() const noexcept { return PendingBytes() == 0U; }

  [[nodiscard]] std::string_view View() const noexcept {
    return std::string_view{buf_}.substr(offset_);
  }

  void Consume(std::size_t bytes) noexcept {
    const std::size_t avail = PendingBytes();
    offset_ += bytes < avail ? bytes : avail;
    if (offset_ >= buf_.size()) {
      buf_.clear();
      offset_ = 0U;
      return;
    }
    if (offset_ >= 4096U && offset_ * 2U >= buf_.size()) {
      buf_.erase(0U, offset_);
      offset_ = 0U;
    }
  }

  void Clear() noexcept {
    buf_.clear();
    offset_ = 0U;
  }

  [[nodiscard]] pike::Result<bool> FlushToFd(int fd) {
    while (!Empty()) {
      const std::string_view v = View();
      const ssize_t n = ::write(fd, v.data(), v.size());
      if (n > 0) {
        Consume(static_cast<std::size_t>(n));
        continue;
      }
      if (n == 0) return false;
      const int err = errno;
      if (err == EINTR) continue;
      if (err == EAGAIN || err == EWOULDBLOCK) return false;
      return pike::Fail(pike::ErrorCode::kIoError, std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    return true;
  }

 private:
  std::string buf_{};
  std::size_t offset_{0U};
};

class RpcDaemonBridgeClient {
 public:
  RpcDaemonBridgeClient(pike::EventLoop& l, pike::UniqueFd sock_fd)
      : loop_(l), fd_(std::move(sock_fd)) {}

  int Run(std::string_view attach_req_json) {
    ScopedSignalFd sig_guard{loop_};
    if (const auto sig_st = sig_guard.Install([this](int signo) {
          caught_signal_ = signo;
          AbortAll();
          if (active_op_ != 0U) loop_.Complete(active_op_);
        });
        !sig_st.has_value()) {
      detail::EmitErr("Error: " + sig_st.error().message);
      return 1;
    }

    const std::optional<int> handshake_err = PerformHandshake(attach_req_json);
    if (handshake_err.has_value()) {
      sig_guard.Close();
      return *handshake_err;
    }
    if (caught_signal_ != 0) {
      sig_guard.Close();
      return 128 + caught_signal_;
    }

    const int rc = RunBridgeLoop();
    AbortAll();
    sig_guard.Close();
    return rc;
  }

 private:
  bool ReadHandshakeChunk(std::string& ack_buf,
                          std::optional<std::string>& ack_line,
                          std::optional<pike::Error>& err) {
    std::array<char, kSocketReadChunkBytes> chunk{};
    for (;;) {
      const ssize_t n = ::read(fd_.Get(), chunk.data(), chunk.size());
      if (n > 0) {
        ack_buf.append(chunk.data(), static_cast<std::size_t>(n));
        const std::size_t nl = ack_buf.find('\n');
        if (nl == std::string::npos) continue;
        std::string line = ack_buf.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (nl + 1U < ack_buf.size()) {
          to_stdout_.Append(std::string_view{ack_buf}.substr(nl + 1U));
        }
        ack_line = std::move(line);
        return true;
      }
      if (n == 0) {
        err =
            pike::MakeError(pike::ErrorCode::kIoError,
                            "pike daemon closed connection during RPC attach");
        return true;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return false;
      err = pike::MakeError(pike::ErrorCode::kIoError,
                            std::string{"read() from daemon socket failed: "} +
                                std::strerror(errno));
      return true;
    }
  }

  static std::optional<int> InterpretAttachAck(std::string_view ack_line) {
    const auto doc = pike::json::ParseDoc(ack_line);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      detail::EmitErr("Error: invalid JSON response from pike daemon");
      return 1;
    }
    const auto root = doc->Root();
    if (!root.GetBool("success").value_or(false)) {
      detail::EmitErr(std::string{
          root.GetString("error").value_or("daemon RPC attach failed")});
      return root.GetString("error_phase") == "startup" ? 2 : 1;
    }
    const auto warns = root.Find("data").Find("warnings");
    if (warns.IsArray()) {
      for (auto it = warns.ArrayIter(); it.Next();) {
        if (const auto s = it.Value().AsString();
            s.has_value() && !s->empty()) {
          detail::EmitErr(pike::StrCat({"Warning: ", *s}));
        }
      }
    }
    return std::nullopt;
  }

  std::optional<int> PerformHandshake(std::string_view attach_req_json) {
    to_sock_.Append(attach_req_json);
    to_sock_.Append("\n");

    const pike::OpId op = loop_.CreateOp();
    active_op_ = op;
    std::string ack_buf;
    std::optional<std::string> ack_line;
    std::optional<pike::Error> err;
    bool write_armed = true;

    auto flush = [&]() {
      if (to_sock_.Empty() || !fd_.Valid()) return;
      const auto res = to_sock_.FlushToFd(fd_.Get());
      if (!res.has_value()) {
        if (!err.has_value()) err = res.error();
        loop_.Complete(op);
        return;
      }
      if (to_sock_.Empty() && write_armed) {
        write_armed = false;
        (void)loop_.ModifyFd(fd_.Get(), EPOLLIN | EPOLLRDHUP);
      }
    };

    const auto reg = loop_.RegisterFd(
        fd_.Get(), EPOLLIN | EPOLLOUT | EPOLLRDHUP, [&](std::uint32_t events) {
          if (ack_line.has_value() || err.has_value() || caught_signal_ != 0) {
            return;
          }
          if ((events & EPOLLOUT) != 0U) {
            flush();
            if (err.has_value()) return;
          }
          if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0U) {
            if (ReadHandshakeChunk(ack_buf, ack_line, err)) {
              loop_.Complete(op);
              return;
            }
          }
          if ((events & EPOLLERR) != 0U && !ack_line.has_value()) {
            err = pike::MakeError(pike::ErrorCode::kIoError,
                                  "daemon socket error during RPC attach");
            loop_.Complete(op);
          }
        });
    if (!reg.has_value()) {
      active_op_ = 0U;
      detail::EmitErr("Error: " + reg.error().message);
      return 1;
    }
    sock_registered_ = true;

    flush();
    if (!ack_line.has_value() && !err.has_value() && caught_signal_ == 0) {
      const auto wait =
          loop_.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{30});
      if (!wait.has_value() && !ack_line.has_value() && !err.has_value() &&
          caught_signal_ == 0) {
        err = pike::MakeError(pike::ErrorCode::kTimeout,
                              "timed out waiting for pike daemon RPC attach");
      }
    }
    if (sock_registered_ && fd_.Valid()) {
      (void)loop_.RemoveFd(fd_.Get());
      sock_registered_ = false;
    }
    active_op_ = 0U;

    if (caught_signal_ != 0) return 128 + caught_signal_;
    if (err.has_value()) {
      detail::EmitErr(pike::FormatError(*err));
      return 1;
    }
    if (!ack_line.has_value()) {
      detail::EmitErr("Error: pike daemon returned no RPC attach response");
      return 1;
    }
    return InterpretAttachAck(*ack_line);
  }

  int RunBridgeLoop() {
    if (const auto nb = EnableNonBlockingStdout(STDOUT_FILENO);
        !nb.has_value()) {
      detail::EmitErr("Error: failed to initialize stdout: " +
                      nb.error().message);
      return 1;
    }

    struct stat st{};
    if (::fstat(STDIN_FILENO, &st) != 0) {
      detail::EmitErr(std::string{"Error: fstat(stdin) failed: "} +
                      std::strerror(errno));
      return 1;
    }

    done_op_ = loop_.CreateOp();
    active_op_ = done_op_;

    if (!S_ISREG(st.st_mode)) {
      if (const auto nb = EnableNonBlockingFd(STDIN_FILENO, "stdin");
          !nb.has_value()) {
        detail::EmitErr("Error: " + nb.error().message);
        return 1;
      }
      const auto reg_in =
          loop_.RegisterFd(STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR,
                           [this](std::uint32_t) { OnStdinReady(); });
      if (reg_in.has_value()) {
        stdin_registered_ = true;
      } else if (reg_in.error().sys_or_http_code != EPERM) {
        detail::EmitErr("Error: failed to watch stdin: " +
                        reg_in.error().message);
        return 1;
      }
    }

    if (!stdin_registered_) {
      if (auto all = detail::ReadAllFromFd(STDIN_FILENO, "stdin")) {
        to_sock_.Append(*all);
        stdin_eof_ = true;
      } else {
        detail::EmitErr("Error: " + all.error().message);
        return 1;
      }
    }

    sock_mask_ = DesiredSocketMask();
    const auto reg_sock = loop_.RegisterFd(
        fd_.Get(), sock_mask_,
        [this](std::uint32_t events) { OnSocketEvent(events); });
    if (!reg_sock.has_value()) {
      detail::EmitErr("Error: " + reg_sock.error().message);
      return 1;
    }
    sock_registered_ = true;

    FlushSocketOut();
    if (!IsDone()) FlushStdout();
    if (!IsDone()) MaybeComplete();

    if (!IsDone()) {
      const pike::Status wait = loop_.RunUntil(
          done_op_, pike::EventLoop::Now() + std::chrono::hours{24});
      if (!wait.has_value() && !IsDone()) {
        detail::EmitErr(pike::FormatError(wait.error()));
        io_failed_ = true;
      }
    }
    active_op_ = 0U;

    if (caught_signal_ != 0) return 128 + caught_signal_;
    return io_failed_ ? 1 : 0;
  }

  [[nodiscard]] bool IsDone() const noexcept {
    return caught_signal_ != 0 || io_failed_ ||
           (sock_read_eof_ && to_stdout_.Empty());
  }

  void MaybeComplete() {
    if (IsDone() && done_op_ != 0U) {
      loop_.Complete(done_op_);
    }
  }

  [[nodiscard]] std::uint32_t DesiredSocketMask() const noexcept {
    std::uint32_t mask = 0U;
    if (!sock_read_eof_ && !sock_read_paused_) {
      mask |= EPOLLIN | EPOLLRDHUP;
    }
    if (!sock_half_closed_ && !to_sock_.Empty()) {
      mask |= EPOLLOUT;
    }
    return mask;
  }

  void UpdateSocketInterest() {
    if (!sock_registered_ || !fd_.Valid()) return;
    const std::uint32_t want = DesiredSocketMask();
    if (want == sock_mask_) return;
    sock_mask_ = want;
    (void)loop_.ModifyFd(fd_.Get(), want);
  }

  void DisarmStdin() noexcept {
    if (stdin_registered_) {
      (void)loop_.RemoveFd(STDIN_FILENO);
      stdin_registered_ = false;
    }
    stdin_paused_ = false;
  }

  void DisarmStdout() noexcept {
    if (stdout_watch_armed_) {
      (void)loop_.RemoveFd(STDOUT_FILENO);
      stdout_watch_armed_ = false;
    }
  }

  void CloseSocket() noexcept {
    if (sock_registered_ && fd_.Valid()) {
      (void)loop_.RemoveFd(fd_.Get());
      sock_registered_ = false;
    }
    fd_.Close();
  }

  void AbortAll() noexcept {
    DisarmStdin();
    DisarmStdout();
    CloseSocket();
  }

  void FailIo(std::string_view msg) {
    if (!io_failed_) {
      io_failed_ = true;
      detail::EmitErr(msg);
    }
    to_sock_.Clear();
    to_stdout_.Clear();
    AbortAll();
    MaybeComplete();
  }

  void OnStdinReady() {
    if (IsDone() || stdin_eof_ || sock_half_closed_) return;
    std::array<char, kSocketReadChunkBytes> buf{};
    for (;;) {
      if (to_sock_.PendingBytes() >= kBridgeHighWaterBytes) {
        if (stdin_registered_) {
          (void)loop_.RemoveFd(STDIN_FILENO);
          stdin_registered_ = false;
          stdin_paused_ = true;
        }
        return;
      }
      const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
      if (n > 0) {
        to_sock_.Append(
            std::string_view{buf.data(), static_cast<std::size_t>(n)});
        FlushSocketOut();
        if (IsDone() || sock_half_closed_) return;
        continue;
      }
      if (n == 0) {
        stdin_eof_ = true;
        DisarmStdin();
        FlushSocketOut();
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      FailIo(std::string{"Error: failed to read stdin: "} +
             std::strerror(errno));
      return;
    }
  }

  void FlushSocketOut() {
    if (IsDone() || sock_half_closed_ || !fd_.Valid()) return;
    if (!to_sock_.Empty()) {
      const auto res = to_sock_.FlushToFd(fd_.Get());
      if (!res.has_value()) {
        const std::int64_t err = res.error().sys_or_http_code;
        if (err == EPIPE || err == ECONNRESET) {
          // Peer closed read side; stop sending and drain any remaining
          // daemon responses from the socket receive buffer.
          sock_half_closed_ = true;
          to_sock_.Clear();
          DisarmStdin();
          UpdateSocketInterest();
          return;
        }
        FailIo("Error: failed to write daemon socket: " + res.error().message);
        return;
      }
    }
    if (stdin_paused_ && !stdin_eof_ && !sock_read_eof_ &&
        to_sock_.PendingBytes() < kBridgeLowWaterBytes) {
      const auto reg =
          loop_.RegisterFd(STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR,
                           [this](std::uint32_t) { OnStdinReady(); });
      if (!reg.has_value()) {
        FailIo("Error: failed to resume stdin watch: " + reg.error().message);
        return;
      }
      stdin_paused_ = false;
      stdin_registered_ = true;
    }
    if (stdin_eof_ && to_sock_.Empty() && !sock_half_closed_ && fd_.Valid()) {
      (void)::shutdown(fd_.Get(), SHUT_WR);
      sock_half_closed_ = true;
    }
    UpdateSocketInterest();
  }

  void ReadFromSocket() {
    if (IsDone() || sock_read_eof_ || !fd_.Valid()) return;
    std::array<char, kSocketReadChunkBytes> buf{};
    for (;;) {
      if (to_stdout_.PendingBytes() >= kBridgeHighWaterBytes) {
        sock_read_paused_ = true;
        UpdateSocketInterest();
        return;
      }
      const ssize_t n = ::read(fd_.Get(), buf.data(), buf.size());
      if (n > 0) {
        to_stdout_.Append(
            std::string_view{buf.data(), static_cast<std::size_t>(n)});
        FlushStdout();
        if (IsDone()) return;
        continue;
      }
      if (n == 0) {
        sock_read_eof_ = true;
        DisarmStdin();
        CloseSocket();
        MaybeComplete();
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      FailIo(std::string{"Error: read() from daemon socket failed: "} +
             std::strerror(errno));
      return;
    }
  }

  void FlushStdout() {
    if (IsDone()) return;
    if (!to_stdout_.Empty()) {
      const auto res = to_stdout_.FlushToFd(STDOUT_FILENO);
      if (!res.has_value()) {
        FailIo("Error: failed to write stdout: " + res.error().message);
        return;
      }
      if (*res) {
        DisarmStdout();
      } else if (!stdout_watch_armed_) {
        const auto reg = loop_.RegisterFd(
            STDOUT_FILENO, EPOLLOUT | EPOLLERR | EPOLLHUP,
            [this](std::uint32_t ev) {
              if ((ev & EPOLLERR) != 0U) {
                FailIo("Error: failed to write stdout: stream error");
                return;
              }
              FlushStdout();
            });
        if (!reg.has_value()) {
          FailIo("Error: failed to watch stdout: " + reg.error().message);
          return;
        }
        stdout_watch_armed_ = true;
      }
    }
    if (sock_read_paused_ && !sock_read_eof_ && fd_.Valid() &&
        to_stdout_.PendingBytes() < kBridgeLowWaterBytes) {
      sock_read_paused_ = false;
      UpdateSocketInterest();
      ReadFromSocket();
      if (IsDone()) return;
    }
    MaybeComplete();
  }

  void OnSocketEvent(std::uint32_t events) {
    if (IsDone()) return;
    if ((events & EPOLLOUT) != 0U) {
      FlushSocketOut();
      if (IsDone()) return;
    }
    if ((events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) != 0U &&
        !sock_read_paused_ && !sock_read_eof_ && fd_.Valid()) {
      ReadFromSocket();
      if (IsDone()) return;
    }
    if ((events & EPOLLERR) != 0U && !IsDone()) {
      FailIo("Error: daemon socket error");
    }
  }

  pike::EventLoop& loop_;
  pike::UniqueFd fd_{};
  pike::OpId active_op_{0U};
  pike::OpId done_op_{0U};
  ByteQueue to_sock_{};
  ByteQueue to_stdout_{};
  std::uint32_t sock_mask_{0U};
  bool stdin_registered_{false};
  bool stdin_paused_{false};
  bool stdin_eof_{false};
  bool stdout_watch_armed_{false};
  bool sock_registered_{false};
  bool sock_half_closed_{false};
  bool sock_read_eof_{false};
  bool sock_read_paused_{false};
  bool io_failed_{false};
  int caught_signal_{0};
};

template <typename RunConnectedFn>
std::optional<int> TryRunViaDaemon(
    const pike::frontend::SessionChannel::Options& runtime,
    const DaemonRouteOptions& route, RunConnectedFn&& run_connected) {
  if (route.mode == DaemonRoutingMode::kOff) {
    return std::nullopt;
  }
  const bool require = route.mode == DaemonRoutingMode::kRequire;
  auto fallback_or_fail = [&](std::string_view msg) -> std::optional<int> {
    if (!require) return std::nullopt;
    detail::EmitErr(pike::StrCat({"Error: ", msg}));
    return 2;
  };
  if (const auto bypass = FindDaemonBypassReason(runtime)) {
    return fallback_or_fail(
        pike::StrCat({"daemon routing cannot be used with ", *bypass,
                      " (use --no-daemon or --daemon=auto)"}));
  }

  const std::string socket_path = route.socket_path.empty()
                                      ? ResolveDefaultDaemonSocketPath()
                                      : route.socket_path;
  (void)::signal(SIGPIPE, SIG_IGN);
  pike::EventLoop loop;
  auto fd_res = ConnectAndVerifyDaemonProfile(loop, socket_path,
                                              runtime.resources.config_dir);
  if (!fd_res.has_value()) {
    return fallback_or_fail(fd_res.error().message);
  }
  return std::forward<RunConnectedFn>(run_connected)(loop, std::move(*fd_res));
}

}  // namespace daemon_detail

std::optional<int> TryRunPrintViaDaemon(const PrintOptions& options,
                                        const DaemonRouteOptions& route) {
  return daemon_detail::TryRunViaDaemon(
      options.runtime, route, [&](pike::EventLoop& loop, pike::UniqueFd fd) {
        const std::string req_json = daemon_detail::BuildDaemonPrintRunRequest(
            options, route.session_key);
        daemon_detail::PrintDaemonStreamClient client{
            loop, std::move(fd), options.output_mode == PrintOutputMode::kJson};
        return client.Run(req_json);
      });
}

std::optional<int> TryRunRpcViaDaemon(const RpcOptions& options,
                                      const DaemonRouteOptions& route) {
  return daemon_detail::TryRunViaDaemon(
      options.runtime, route, [&](pike::EventLoop& loop, pike::UniqueFd fd) {
        const std::string req_json = daemon_detail::BuildDaemonAttachRpcRequest(
            options, route.session_key);
        daemon_detail::RpcDaemonBridgeClient client{loop, std::move(fd)};
        return client.Run(req_json);
      });
}

std::string FormatDaemonHelp() {
  return "Usage:\n"
         "  pike daemon start [--socket <path>] [--idle-ttl <duration|0>] "
         "[--max-sessions <n>] [RUNTIME OPTIONS]\n"
         "  pike daemon status [--socket <path>] [--json]\n"
         "  pike daemon stop [--socket <path>]\n"
         "  pike daemon sessions [--socket <path>] [--json]\n"
         "  pike daemon exec [--socket <path>] [--key <key>] [--cwd <dir>] "
         "[--model <pattern>] [--json] <prompt...>\n"
         "\n"
         "Start governance options:\n"
         "  --idle-ttl <duration|0>   Expire idle detached Quiescent keyed "
         "sessions (default: 30m; 0 disables)\n"
         "  --max-sessions <n>        Maximum concurrently hosted sessions "
         "(default: 16; positive integer)\n";
}

pike::Result<DaemonStartPlan> ParseDaemonStartArgs(
    std::span<const std::string_view> args, bool env_offline) {
  DaemonStartPlan plan{};
  plan.options.install_signal_handlers = true;
  plan.options.runtime.offline = env_offline;
  std::optional<std::string> thinking_arg;
  std::optional<std::string> idle_ttl_arg;
  std::optional<std::string> max_sessions_arg;

  const std::array<detail::ArgSpec, 14> specs = {{
      detail::ArgSpec::Str("--socket", &plan.options.socket_path),
      detail::ArgSpec::Opt("--idle-ttl", &idle_ttl_arg),
      detail::ArgSpec::Opt("--max-sessions", &max_sessions_arg),
      detail::ArgSpec::Str("--provider",
                           &plan.options.runtime.provider_override),
      detail::ArgSpec::Str("--model", &plan.options.runtime.model_pattern),
      detail::ArgSpec::Str("--api-key", &plan.options.runtime.api_key_override),
      detail::ArgSpec::Opt("--thinking", &thinking_arg),
      detail::ArgSpec::Flag("--offline", &plan.options.runtime.offline),
      detail::ArgSpec::Flag("--no-tools", &plan.options.runtime.tools.no_tools,
                            "-nt"),
      detail::ArgSpec::Flag("--no-mcp", &plan.options.runtime.tools.no_mcp),
      detail::ArgSpec::Flag("--no-context-files",
                            &plan.options.runtime.resources.no_context_files,
                            "-nc"),
      detail::ArgSpec::Flag("--no-skills",
                            &plan.options.runtime.resources.no_skills, "-ns"),
      detail::ArgSpec::Flag("--no-prompt-templates",
                            &plan.options.runtime.resources.no_prompt_templates,
                            "-np"),
      detail::ArgSpec::Flag("--no-themes",
                            &plan.options.runtime.resources.no_themes),
  }};
  PIKE_ASSIGN_OR_RETURN(
      const auto parsed,
      detail::ParseArgs(args, specs,
                        {.error_style = detail::ArgErrorStyle::kSubcommand}));
  if (parsed.help_requested) {
    plan.help_requested = true;
    return plan;
  }
  if (!parsed.positionals.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Error: 'pike daemon start' accepts no positional arguments");
  }
  if (thinking_arg.has_value()) {
    const auto lvl = pike::ai::ParseThinkingLevel(*thinking_arg);
    if (!lvl.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Error: invalid thinking level '" + *thinking_arg + "'");
    }
    plan.options.runtime.thinking_level = lvl;
  }
  if (idle_ttl_arg.has_value()) {
    PIKE_ASSIGN_OR_RETURN(plan.options.idle_ttl,
                          daemon_detail::ParseIdleTtlDuration(*idle_ttl_arg));
  }
  if (max_sessions_arg.has_value()) {
    const auto cap = detail::ParseUnsignedInt<std::size_t>(*max_sessions_arg);
    if (!cap.has_value() || *cap == 0U) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Error: invalid --max-sessions value '" +
                            *max_sessions_arg +
                            "' (expected positive integer >= 1)");
    }
    plan.options.max_sessions = *cap;
  }
  return plan;
}

namespace {

int RunDaemonStart(std::span<const std::string_view> tail) {
  const char* env_offline = std::getenv("PIKE_OFFLINE");
  const bool offline =
      env_offline != nullptr && detail::IsTruthyEnvFlag(env_offline);
  auto plan = ParseDaemonStartArgs(tail, offline);
  if (!plan.has_value()) {
    detail::EmitErr(plan.error().message);
    return 2;
  }
  if (plan->help_requested) {
    detail::EmitOut(FormatDaemonHelp());
    return 0;
  }

  pike::EventLoop loop;
  DaemonServer server{loop, std::move(plan->options)};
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
