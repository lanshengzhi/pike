#include "pike/tui/TuiApp.hpp"

#include "KeepAwake.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalSession.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tui/TuiSession.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::chrono::hours kLifetime{24 * 365};
constexpr auto kClipboardListTimeout = std::chrono::milliseconds{1000};
constexpr auto kClipboardReadTimeout = std::chrono::milliseconds{2000};
constexpr std::size_t kMaxClipboardListBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxClipboardReadBytes = std::size_t{20} * 1024 * 1024;

using pike::ToLowerAscii;

enum class ClipboardBackend : std::uint8_t {
  kNone = 0,
  kWayland,
  kX11,
};

struct ClipboardEnvironment {
  std::string wayland_display{};
  std::string xdg_session_type{};
  std::string display{};
};

struct SelectedClipboardMime {
  enum class Kind : std::uint8_t {
    kNone = 0,
    kImage,
    kText,
  };

  Kind kind{Kind::kNone};
  // Raw target advertised by clipboard server (passed to --type / -t).
  std::string raw_target{};
  // Normalized base MIME type (lowercased, parameters stripped).
  std::string mime_type{};
};

struct ClipboardCommandPlan {
  ClipboardBackend backend{ClipboardBackend::kNone};
  std::vector<std::string> list_targets_argv{};
  bool allow_x11_fallback_on_spawn_failure{false};
};

std::string_view TrimAsciiView(std::string_view text) noexcept {
  return pike::TrimAscii(text);
}

bool EqualsAsciiCaseInsensitive(std::string_view a,
                                std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ContainsAsciiCaseInsensitive(std::string_view haystack,
                                  std::string_view needle) noexcept {
  if (needle.empty()) {
    return true;
  }
  if (haystack.size() < needle.size()) {
    return false;
  }
  for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    if (EqualsAsciiCaseInsensitive(haystack.substr(i, needle.size()), needle)) {
      return true;
    }
  }
  return false;
}

std::string BaseMimeType(std::string_view mime_type) {
  const std::size_t semi = mime_type.find(';');
  const std::string_view base =
      semi == std::string_view::npos ? mime_type : mime_type.substr(0, semi);
  return ToLowerAscii(TrimAsciiView(base));
}

bool HasUtf8CharsetParam(std::string_view raw_target) {
  std::size_t semi = raw_target.find(';');
  while (semi != std::string_view::npos) {
    const std::size_t next = raw_target.find(';', semi + 1);
    const std::string_view param =
        next == std::string_view::npos
            ? raw_target.substr(semi + 1)
            : raw_target.substr(semi + 1, next - (semi + 1));
    std::string compact;
    compact.reserve(param.size());
    for (const char c : param) {
      if (c != ' ' && c != '\t' && c != '"') {
        compact.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
    }
    if (compact == "charset=utf-8" || compact == "charset=utf8") {
      return true;
    }
    semi = next;
  }
  return false;
}

std::string FirstLineOrFallback(std::string_view text,
                                std::string_view fallback) {
  const std::size_t eol = text.find_first_of("\r\n");
  const std::string_view first =
      TrimAsciiView(eol == std::string_view::npos ? text : text.substr(0, eol));
  return first.empty() ? std::string{fallback} : std::string{first};
}

ClipboardEnvironment ReadClipboardEnvironment() {
  ClipboardEnvironment env;
  if (const char* w = std::getenv("WAYLAND_DISPLAY"); w != nullptr) {
    env.wayland_display = w;
  }
  if (const char* s = std::getenv("XDG_SESSION_TYPE"); s != nullptr) {
    env.xdg_session_type = s;
  }
  if (const char* d = std::getenv("DISPLAY"); d != nullptr) {
    env.display = d;
  }
  return env;
}

ClipboardBackend DetectClipboardBackend(
    const ClipboardEnvironment& env) noexcept {
  if (!env.wayland_display.empty() ||
      EqualsAsciiCaseInsensitive(TrimAsciiView(env.xdg_session_type),
                                 "wayland")) {
    return ClipboardBackend::kWayland;
  }
  if (!env.display.empty()) {
    return ClipboardBackend::kX11;
  }
  return ClipboardBackend::kNone;
}

std::vector<std::string> ParseClipboardTargetList(std::string_view raw_output) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= raw_output.size()) {
    const std::size_t nl = raw_output.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? raw_output.substr(pos)
                                      : raw_output.substr(pos, nl - pos);
    const std::string_view trimmed = TrimAsciiView(line);
    if (!trimmed.empty()) {
      out.emplace_back(trimmed);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return out;
}

SelectedClipboardMime SelectPreferredClipboardMime(
    const std::vector<std::string>& targets) {
  struct NormalizedTarget {
    std::string_view raw;
    std::string base;
  };
  std::vector<NormalizedTarget> normalized;
  normalized.reserve(targets.size());
  for (const std::string& t : targets) {
    const std::string_view trimmed = TrimAsciiView(t);
    if (!trimmed.empty()) {
      normalized.push_back(NormalizedTarget{
          .raw = trimmed,
          .base = BaseMimeType(trimmed),
      });
    }
  }

  constexpr std::array<std::string_view, 4> kPreferredImageMimes = {
      "image/png",
      "image/jpeg",
      "image/webp",
      "image/gif",
  };
  for (const std::string_view preferred : kPreferredImageMimes) {
    for (const NormalizedTarget& item : normalized) {
      if (item.base == preferred) {
        return SelectedClipboardMime{
            .kind = SelectedClipboardMime::Kind::kImage,
            .raw_target = std::string{item.raw},
            .mime_type = item.base,
        };
      }
    }
  }

  for (const NormalizedTarget& item : normalized) {
    if (item.base == "text/plain" && HasUtf8CharsetParam(item.raw)) {
      return SelectedClipboardMime{
          .kind = SelectedClipboardMime::Kind::kText,
          .raw_target = std::string{item.raw},
          .mime_type = "text/plain",
      };
    }
  }
  for (const NormalizedTarget& item : normalized) {
    if (EqualsAsciiCaseInsensitive(item.raw, "UTF8_STRING")) {
      return SelectedClipboardMime{
          .kind = SelectedClipboardMime::Kind::kText,
          .raw_target = std::string{item.raw},
          .mime_type = "text/plain",
      };
    }
  }
  for (const NormalizedTarget& item : normalized) {
    if (item.base == "text/plain") {
      return SelectedClipboardMime{
          .kind = SelectedClipboardMime::Kind::kText,
          .raw_target = std::string{item.raw},
          .mime_type = "text/plain",
      };
    }
  }
  for (const std::string_view fallback_atom : {"TEXT", "STRING"}) {
    for (const NormalizedTarget& item : normalized) {
      if (EqualsAsciiCaseInsensitive(item.raw, fallback_atom)) {
        return SelectedClipboardMime{
            .kind = SelectedClipboardMime::Kind::kText,
            .raw_target = std::string{item.raw},
            .mime_type = "text/plain",
        };
      }
    }
  }
  return {};
}

std::vector<std::string> ListClipboardTargetsArgv(ClipboardBackend backend) {
  if (backend == ClipboardBackend::kWayland) {
    return {"wl-paste", "--list-types"};
  }
  if (backend == ClipboardBackend::kX11) {
    return {"xclip", "-selection", "clipboard", "-t", "TARGETS", "-o"};
  }
  return {};
}

ClipboardCommandPlan PlanClipboardProbe(const ClipboardEnvironment& env) {
  const ClipboardBackend backend = DetectClipboardBackend(env);
  if (backend == ClipboardBackend::kNone) {
    return {};
  }
  return ClipboardCommandPlan{
      .backend = backend,
      .list_targets_argv = ListClipboardTargetsArgv(backend),
      .allow_x11_fallback_on_spawn_failure =
          backend == ClipboardBackend::kWayland && !env.display.empty(),
  };
}

std::vector<std::string> BuildClipboardReadArgv(
    ClipboardBackend backend, const SelectedClipboardMime& selection) {
  if (selection.kind == SelectedClipboardMime::Kind::kNone) {
    return {};
  }
  if (backend == ClipboardBackend::kWayland) {
    if (selection.kind == SelectedClipboardMime::Kind::kImage) {
      return {"wl-paste", "--type", selection.raw_target, "--no-newline"};
    }
    return {"wl-paste", "--no-newline"};
  }
  if (backend == ClipboardBackend::kX11) {
    if (selection.kind == SelectedClipboardMime::Kind::kImage) {
      return {"xclip", "-selection",         "clipboard",
              "-t",    selection.raw_target, "-o"};
    }
    return {"xclip", "-selection", "clipboard", "-o"};
  }
  return {};
}

std::vector<std::string> BuildX11TextFallbackArgv() {
  return {"xsel", "--clipboard", "--output"};
}

bool IsEmptyClipboardOutput(ClipboardBackend backend, int exit_code,
                            std::string_view stdout_data,
                            std::string_view stderr_data) noexcept {
  if (exit_code == 0) {
    return stdout_data.empty();
  }
  if (backend == ClipboardBackend::kWayland) {
    return ContainsAsciiCaseInsensitive(stderr_data, "nothing is copied") ||
           ContainsAsciiCaseInsensitive(stderr_data, "no selection");
  }
  if (backend == ClipboardBackend::kX11) {
    return ContainsAsciiCaseInsensitive(stderr_data, "target ") ||
           ContainsAsciiCaseInsensitive(stderr_data, "not available") ||
           ContainsAsciiCaseInsensitive(stderr_data, "can't convert") ||
           ContainsAsciiCaseInsensitive(stderr_data, "selection is empty");
  }
  return false;
}

std::vector<std::string> SplitShellArgs(std::string_view cmd) {
  std::vector<std::string> out;
  std::string current;
  char quote = '\0';
  for (std::size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else {
        current.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == ' ' || c == '\t') {
      if (!current.empty()) {
        out.push_back(std::move(current));
        current.clear();
      }
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) {
    out.push_back(std::move(current));
  }
  return out;
}

sigset_t MakeTerminalSignalMask() noexcept {
  sigset_t mask{};
  sigemptyset(&mask);
  sigaddset(&mask, SIGWINCH);
  sigaddset(&mask, SIGTSTP);
  sigaddset(&mask, SIGHUP);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGPIPE);
  return mask;
}

// Blocks terminal lifecycle signals (SIGWINCH, SIGTSTP, SIGHUP, SIGTERM,
// SIGPIPE) on the calling thread for its lifetime so any helper threads
// spawned afterwards inherit the blocked mask and never steal process-directed
// signals from signalfd.
class ScopedTerminalSignalMask {
 public:
  ScopedTerminalSignalMask() noexcept : mask_(MakeTerminalSignalMask()) {
    blocked_ = (::pthread_sigmask(SIG_BLOCK, &mask_, &previous_) == 0);
  }

  ~ScopedTerminalSignalMask() {
    if (blocked_) {
      // Drain any pending SIGPIPE generated after signalfd teardown so
      // restoring `previous_` cannot raise SIGPIPE on exit.
      if (sigismember(&previous_, SIGPIPE) == 0) {
        sigset_t pipe_set{};
        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        sigset_t pending{};
        sigemptyset(&pending);
        if (::sigpending(&pending) == 0 &&
            sigismember(&pending, SIGPIPE) == 1) {
          const timespec zero{.tv_sec = 0, .tv_nsec = 0};
          (void)::sigtimedwait(&pipe_set, nullptr, &zero);
        }
      }
      (void)::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
  }

  [[nodiscard]] bool blocked() const noexcept { return blocked_; }
  [[nodiscard]] const sigset_t& mask() const noexcept { return mask_; }

  ScopedTerminalSignalMask(const ScopedTerminalSignalMask&) = delete;
  ScopedTerminalSignalMask& operator=(const ScopedTerminalSignalMask&) = delete;
  ScopedTerminalSignalMask(ScopedTerminalSignalMask&&) = delete;
  ScopedTerminalSignalMask& operator=(ScopedTerminalSignalMask&&) = delete;

 private:
  sigset_t mask_{};
  sigset_t previous_{};
  bool blocked_{false};
};

// SIGWINCH, SIGTSTP, SIGHUP, SIGTERM, and SIGPIPE via signalfd keep resize,
// suspend, and graceful termination on the single-threaded epoll EventLoop
// (ADR-0001).
class TerminalSignalWatcher {
 public:
  TerminalSignalWatcher(pike::EventLoop& loop,
                        std::move_only_function<void()> on_resize,
                        std::move_only_function<void()> on_suspend,
                        std::move_only_function<void(int)> on_terminate)
      : loop_(loop) {
    if (!signal_mask_.blocked()) {
      status_ = pike::Fail(pike::ErrorCode::kIoError,
                           "failed to block terminal lifecycle signals");
      return;
    }
    fd_.Reset(::signalfd(-1, &signal_mask_.mask(), SFD_NONBLOCK | SFD_CLOEXEC));
    if (!fd_) {
      status_ =
          pike::Fail(pike::ErrorCode::kIoError,
                     std::string{"signalfd failed: "} + std::strerror(errno));
      return;
    }
    const int raw_fd = fd_.Get();
    const pike::Status registered = loop.RegisterFd(
        raw_fd, EPOLLIN,
        [fd = raw_fd, on_resize = std::move(on_resize),
         on_suspend = std::move(on_suspend),
         on_terminate = std::move(on_terminate)](std::uint32_t) mutable {
          bool saw_winch = false;
          bool saw_tstp = false;
          int term_signo = 0;
          signalfd_siginfo info{};
          while (::read(fd, &info, sizeof(info)) ==
                 static_cast<ssize_t>(sizeof(info))) {
            if (info.ssi_signo == SIGHUP || info.ssi_signo == SIGTERM) {
              if (term_signo == 0) {
                term_signo = static_cast<int>(info.ssi_signo);
              }
            } else if (info.ssi_signo == SIGTSTP) {
              saw_tstp = true;
            } else if (info.ssi_signo == SIGWINCH) {
              saw_winch = true;
            }
          }
          if (term_signo != 0) {
            if (on_terminate) on_terminate(term_signo);
          } else if (saw_tstp) {
            if (on_suspend) on_suspend();
          } else if (saw_winch) {
            if (on_resize) on_resize();
          }
        });
    if (!registered.has_value()) {
      (void)fd_.Close();
      status_ = registered;
    }
  }

  [[nodiscard]] const pike::Status& status() const noexcept { return status_; }

  ~TerminalSignalWatcher() {
    if (fd_.Valid()) {
      (void)loop_.RemoveFd(fd_.Get());
      (void)fd_.Close();
    }
  }

  // Drains queued signals after returning from an external editor or SIGTSTP
  // suspend, returning any SIGHUP/SIGTERM that arrived in the meantime so
  // termination is never silently dropped.
  [[nodiscard]] int DrainPending() const noexcept {
    if (!fd_) {
      return 0;
    }
    int term_signo = 0;
    signalfd_siginfo info{};
    while (::read(fd_.Get(), &info, sizeof(info)) ==
           static_cast<ssize_t>(sizeof(info))) {
      if ((info.ssi_signo == SIGHUP || info.ssi_signo == SIGTERM) &&
          term_signo == 0) {
        term_signo = static_cast<int>(info.ssi_signo);
      }
    }
    return term_signo;
  }

  TerminalSignalWatcher(const TerminalSignalWatcher&) = delete;
  TerminalSignalWatcher& operator=(const TerminalSignalWatcher&) = delete;
  TerminalSignalWatcher(TerminalSignalWatcher&&) = delete;
  TerminalSignalWatcher& operator=(TerminalSignalWatcher&&) = delete;

 private:
  pike::EventLoop& loop_;
  ScopedTerminalSignalMask signal_mask_{};
  pike::UniqueFd fd_{};
  pike::Status status_{pike::Ok()};
};

// Concrete POSIX TTY adapter implementing TerminalPort for RunTui.
class PosixTerminalPort final : public TerminalPort {
 public:
  PosixTerminalPort(pike::EventLoop& loop, RawTerminal& raw_terminal,
                    pike::OpId lifetime_op)
      : loop_(loop),
        raw_terminal_(raw_terminal),
        keep_awake_(loop, MakeKeepAwakeConfig()),
        clipboard_procs_(loop),
        lifetime_op_(lifetime_op) {}

  PosixTerminalPort(const PosixTerminalPort&) = delete;
  PosixTerminalPort& operator=(const PosixTerminalPort&) = delete;
  PosixTerminalPort(PosixTerminalPort&&) = delete;
  PosixTerminalPort& operator=(PosixTerminalPort&&) = delete;

  ~PosixTerminalPort() override {
    lifetime_.Invalidate();
    ++clipboard_generation_;
    if (clipboard_op_.has_value()) {
      (void)clipboard_procs_.Cancel(*clipboard_op_);
      clipboard_op_.reset();
    }
  }

  void WriteOutput(std::string_view bytes) override {
    std::size_t written = 0;
    while (written < bytes.size()) {
      const ssize_t chunk = ::write(STDOUT_FILENO, bytes.data() + written,
                                    bytes.size() - written);
      if (chunk < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      written += static_cast<std::size_t>(chunk);
    }
  }

  [[nodiscard]] std::optional<TerminalSize> QuerySize() const override {
    return QueryTerminalSize(STDOUT_FILENO);
  }

  void ReadClipboardAsync(
      std::function<void(ClipboardPaste)> callback) override {
    if (!callback) {
      return;
    }
    if (clipboard_op_.has_value()) {
      (void)clipboard_procs_.Cancel(*clipboard_op_);
      clipboard_op_.reset();
    }
    const std::uint64_t gen = ++clipboard_generation_;
    const ClipboardEnvironment env = ReadClipboardEnvironment();
    const ClipboardCommandPlan plan = PlanClipboardProbe(env);
    if (plan.backend == ClipboardBackend::kNone) {
      callback(ClipboardPaste{
          .kind = ClipboardPaste::Kind::kUnavailable,
          .error_message = "no Wayland or X11 display detected",
      });
      return;
    }
    StartClipboardProbe(plan.backend,
                        plan.backend == ClipboardBackend::kWayland,
                        plan.allow_x11_fallback_on_spawn_failure,
                        plan.list_targets_argv, gen, std::move(callback));
  }

  pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) override {
    const std::vector<std::string> parts = SplitShellArgs(editor_cmd);
    if (parts.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid external editor command");
    }

    std::string dir_tmpl = "/tmp/pike-editor-XXXXXX";
    if (::mkdtemp(dir_tmpl.data()) == nullptr) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create temp dir for external editor");
    }
    const std::string tmp_dir = dir_tmpl;
    const std::string tmp_file = tmp_dir + "/prompt.md";
    {
      pike::UniqueFile f = pike::OpenFile(tmp_file.c_str(), "wb");
      if (f == nullptr) {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        return pike::Fail(pike::ErrorCode::kIoError,
                          "failed to create temp file for external editor");
      }
      [[maybe_unused]] const std::size_t written =
          std::fwrite(initial_text.data(), 1, initial_text.size(), f.get());
      (void)pike::CloseFile(f);
    }

    raw_terminal_.Suspend();

    struct sigaction ignore_sig{};
    ignore_sig.sa_handler = SIG_IGN;
    sigemptyset(&ignore_sig.sa_mask);
    struct sigaction prev_int{};
    struct sigaction prev_quit{};
    const bool saved_int = (::sigaction(SIGINT, &ignore_sig, &prev_int) == 0);
    const bool saved_quit =
        (::sigaction(SIGQUIT, &ignore_sig, &prev_quit) == 0);

    const pid_t pid = ::fork();
    int exit_status = -1;
    if (pid == 0) {
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      (void)::sigaction(SIGINT, &dfl, nullptr);
      (void)::sigaction(SIGQUIT, &dfl, nullptr);
      (void)::sigaction(SIGTSTP, &dfl, nullptr);
      (void)::sigaction(SIGWINCH, &dfl, nullptr);
      sigset_t empty_mask{};
      sigemptyset(&empty_mask);
      (void)::sigprocmask(SIG_SETMASK, &empty_mask, nullptr);

      std::vector<std::string> args = parts;
      args.push_back(tmp_file);
      std::vector<char*> argv;
      argv.reserve(args.size() + 1);
      for (std::string& a : args) {
        argv.push_back(a.data());
      }
      argv.push_back(nullptr);
      ::execvp(argv[0], argv.data());
      _exit(127);
    } else if (pid > 0) {
      int st = 0;
      while (::waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) break;
      }
      if (WIFEXITED(st)) {
        exit_status = WEXITSTATUS(st);
      }
    }

    if (saved_quit) {
      (void)::sigaction(SIGQUIT, &prev_quit, nullptr);
    }
    if (saved_int) {
      (void)::sigaction(SIGINT, &prev_int, nullptr);
    }
    if (auto drain = drain_signals_) {
      drain();
    }

    (void)raw_terminal_.Resume();

    std::string updated;
    bool loaded = false;
    if (exit_status == 0) {
      if (auto content = pike::ReadFileToString(tmp_file);
          content.has_value()) {
        updated = std::move(*content);
        if (updated.ends_with('\n')) {
          updated.pop_back();
        }
        loaded = true;
      }
    }

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    if (exit_status != 0) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "external editor exited with code " + std::to_string(exit_status));
    }
    if (!loaded) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to read external editor output");
    }
    return updated;
  }

  void SetKeepAwake(bool active) override {
    if (active) {
      keep_awake_.Acquire();
    } else {
      keep_awake_.Release();
    }
  }

  void NotifyTurnComplete() override {
    const std::string notify =
        FormatCompletionNotification(::isatty(STDOUT_FILENO) == 1);
    if (!notify.empty()) {
      WriteOutput(notify);
    }
  }

  void SetDrainSignals(std::function<void()> fn) {
    drain_signals_ = std::move(fn);
  }

  void SuspendProcess() override {
    if (suspending_) {
      return;
    }
    suspending_ = true;

    const bool was_keep_awake = keep_awake_.held();
    keep_awake_.Release();
    raw_terminal_.Suspend();

    struct sigaction ignore_int{};
    ignore_int.sa_handler = SIG_IGN;
    sigemptyset(&ignore_int.sa_mask);
    struct sigaction prev_int{};
    const bool saved_int = (::sigaction(SIGINT, &ignore_int, &prev_int) == 0);

    struct sigaction default_tstp{};
    default_tstp.sa_handler = SIG_DFL;
    sigemptyset(&default_tstp.sa_mask);
    struct sigaction prev_tstp{};
    const bool saved_tstp =
        (::sigaction(SIGTSTP, &default_tstp, &prev_tstp) == 0);

    sigset_t tstp_set{};
    sigemptyset(&tstp_set);
    sigaddset(&tstp_set, SIGTSTP);
    sigset_t prev_mask{};
    const bool changed_mask =
        (::pthread_sigmask(SIG_UNBLOCK, &tstp_set, &prev_mask) == 0);

    (void)::kill(0, SIGTSTP);

    if (changed_mask) {
      (void)::pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
    }
    if (saved_tstp) {
      (void)::sigaction(SIGTSTP, &prev_tstp, nullptr);
    }
    if (saved_int) {
      (void)::sigaction(SIGINT, &prev_int, nullptr);
    }
    if (auto drain = drain_signals_) {
      drain();
    }

    (void)raw_terminal_.Resume();
    if (was_keep_awake) {
      keep_awake_.Acquire();
    }
    suspending_ = false;
  }

  void RequestExit(int /*code*/) override {
    keep_awake_.Release();
    if (lifetime_op_ != 0) {
      loop_.Complete(lifetime_op_);
    }
  }

 private:
  static pike::ProcDriver::SpawnConfig MakeClipboardSpawnConfig(
      std::chrono::milliseconds timeout, std::size_t max_bytes) {
    pike::ProcDriver::SpawnConfig cfg;
    cfg.max_output_bytes = max_bytes;
    cfg.retain_output = true;
    cfg.deadline = pike::EventLoop::Now() + timeout;
    cfg.termination_grace = pike::EventLoop::Milliseconds{0};
    cfg.working_directory = "/";
    return cfg;
  }

  static std::string UnavailableClipboardHint(bool started_on_wayland,
                                              ClipboardBackend backend) {
    if (started_on_wayland && backend == ClipboardBackend::kX11) {
      return "clipboard utility unavailable (install wl-clipboard, xclip, or "
             "xsel)";
    }
    if (backend == ClipboardBackend::kWayland) {
      return "clipboard utility unavailable (install wl-clipboard)";
    }
    return "clipboard utility unavailable (install xclip or xsel)";
  }

  void DeliverClipboardOutcomeError(
      const pike::ProcDriver::Outcome& outcome, std::string_view context,
      const std::function<void(ClipboardPaste)>& cb) {
    if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
      cb(ClipboardPaste{
          .kind = ClipboardPaste::Kind::kError,
          .error_message = std::string{context} + " timed out",
      });
      return;
    }
    if (outcome.reason == pike::ProcDriver::ExitReason::kSignaled) {
      cb(ClipboardPaste{
          .kind = ClipboardPaste::Kind::kError,
          .error_message = std::string{context} + " terminated by signal " +
                           std::to_string(outcome.term_signal),
      });
      return;
    }
    cb(ClipboardPaste{
        .kind = ClipboardPaste::Kind::kError,
        .error_message = FirstLineOrFallback(
            outcome.stderr_data, std::string{context} + " exited with code " +
                                     std::to_string(outcome.exit_code)),
    });
  }

  void SpawnClipboardCommand(
      ClipboardBackend backend, std::string_view context,
      std::vector<std::string> argv, std::chrono::milliseconds timeout,
      std::size_t max_bytes, std::uint64_t gen,
      std::function<void(ClipboardPaste)> cb,
      std::move_only_function<void()> on_spawn_failed,
      std::move_only_function<void(std::string_view)> on_stdout,
      std::move_only_function<bool()> on_nonzero_exit = {}) {
    auto spawned = clipboard_procs_.Spawn(
        std::move(argv), MakeClipboardSpawnConfig(timeout, max_bytes),
        [](pike::ProcDriver::Stream, std::string_view) {},
        [self = lifetime_.Weak(), backend, context = std::string{context}, gen,
         cb, on_spawn_failed = std::move(on_spawn_failed),
         on_stdout = std::move(on_stdout),
         on_nonzero_exit = std::move(on_nonzero_exit)](
            pike::OpId op, const pike::ProcDriver::Outcome& outcome) mutable {
          auto* host = self.Get();
          if (host == nullptr || gen != host->clipboard_generation_) {
            return;
          }
          if (host->clipboard_op_.has_value() && *host->clipboard_op_ == op) {
            host->clipboard_op_.reset();
          }
          if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
            return;
          }
          if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
            if (on_spawn_failed) {
              on_spawn_failed();
            }
            return;
          }
          if (outcome.reason != pike::ProcDriver::ExitReason::kExited) {
            host->DeliverClipboardOutcomeError(outcome, context, cb);
            return;
          }
          if (outcome.exit_code != 0) {
            if (on_nonzero_exit && on_nonzero_exit()) {
              return;
            }
            if (IsEmptyClipboardOutput(backend, outcome.exit_code,
                                       outcome.stdout_data,
                                       outcome.stderr_data)) {
              cb(ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty});
            } else {
              host->DeliverClipboardOutcomeError(outcome, context, cb);
            }
            return;
          }
          if (outcome.stdout_truncated) {
            cb(ClipboardPaste{
                .kind = ClipboardPaste::Kind::kError,
                .error_message = "clipboard content exceeds 20 MB limit",
            });
            return;
          }
          on_stdout(outcome.stdout_data);
        });
    if (!spawned.has_value()) {
      cb(ClipboardPaste{
          .kind = ClipboardPaste::Kind::kError,
          .error_message =
              std::string{pike::ErrorCodeName(spawned.error().code)} + ": " +
              spawned.error().message,
      });
      return;
    }
    clipboard_op_ = *spawned;
  }

  void StartClipboardProbe(ClipboardBackend backend, bool started_on_wayland,
                           bool allow_x11_fallback,
                           std::vector<std::string> argv, std::uint64_t gen,
                           std::function<void(ClipboardPaste)> callback) {
    SpawnClipboardCommand(
        backend, "clipboard probe", std::move(argv), kClipboardListTimeout,
        kMaxClipboardListBytes, gen, callback,
        [this, backend, started_on_wayland, allow_x11_fallback, gen,
         callback]() {
          if (backend == ClipboardBackend::kWayland && allow_x11_fallback) {
            StartClipboardProbe(
                ClipboardBackend::kX11, started_on_wayland,
                /*allow_x11_fallback=*/false,
                ListClipboardTargetsArgv(ClipboardBackend::kX11), gen,
                callback);
            return;
          }
          if (backend == ClipboardBackend::kX11) {
            StartXselTextFallback(started_on_wayland, gen, callback);
            return;
          }
          callback(ClipboardPaste{
              .kind = ClipboardPaste::Kind::kUnavailable,
              .error_message =
                  UnavailableClipboardHint(started_on_wayland, backend),
          });
        },
        [this, backend, started_on_wayland, gen,
         callback](std::string_view stdout_data) {
          const std::vector<std::string> targets =
              ParseClipboardTargetList(stdout_data);
          const SelectedClipboardMime selected =
              SelectPreferredClipboardMime(targets);
          if (selected.kind == SelectedClipboardMime::Kind::kNone) {
            callback(ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty});
            return;
          }
          StartClipboardPayloadRead(backend, started_on_wayland, selected, gen,
                                    callback);
        });
  }

  void StartClipboardPayloadRead(ClipboardBackend backend,
                                 bool started_on_wayland,
                                 SelectedClipboardMime selected,
                                 std::uint64_t gen,
                                 std::function<void(ClipboardPaste)> callback,
                                 bool allow_x11_target_retry = true) {
    std::vector<std::string> argv =
        (backend == ClipboardBackend::kX11 && !allow_x11_target_retry &&
         !selected.raw_target.empty())
            ? std::vector<std::string>{"xclip",
                                       "-selection",
                                       "clipboard",
                                       "-t",
                                       selected.raw_target,
                                       "-o"}
            : BuildClipboardReadArgv(backend, selected);
    const bool can_retry_x11_target =
        allow_x11_target_retry && backend == ClipboardBackend::kX11 &&
        selected.kind == SelectedClipboardMime::Kind::kText &&
        !selected.raw_target.empty();
    SpawnClipboardCommand(
        backend, "clipboard read", std::move(argv), kClipboardReadTimeout,
        kMaxClipboardReadBytes, gen, callback,
        [callback, started_on_wayland, backend]() {
          callback(ClipboardPaste{
              .kind = ClipboardPaste::Kind::kUnavailable,
              .error_message =
                  UnavailableClipboardHint(started_on_wayland, backend),
          });
        },
        [callback, selected](std::string_view stdout_data) {
          if (stdout_data.empty()) {
            callback(ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty});
            return;
          }
          if (selected.kind == SelectedClipboardMime::Kind::kImage) {
            const auto* raw_ptr =
                reinterpret_cast<const std::uint8_t*>(stdout_data.data());
            std::vector<std::uint8_t> bytes(raw_ptr,
                                            raw_ptr + stdout_data.size());
            callback(ClipboardPaste{
                .kind = ClipboardPaste::Kind::kImage,
                .bytes = std::move(bytes),
                .mime_type = selected.mime_type,
            });
            return;
          }
          callback(ClipboardPaste{
              .kind = ClipboardPaste::Kind::kText,
              .text = std::string{stdout_data},
              .mime_type = selected.mime_type,
          });
        },
        [this, backend, started_on_wayland, selected, gen, callback,
         can_retry_x11_target]() -> bool {
          if (!can_retry_x11_target) {
            return false;
          }
          StartClipboardPayloadRead(backend, started_on_wayland, selected, gen,
                                    callback,
                                    /*allow_x11_target_retry=*/false);
          return true;
        });
  }

  void StartXselTextFallback(bool started_on_wayland, std::uint64_t gen,
                             std::function<void(ClipboardPaste)> callback) {
    SpawnClipboardCommand(
        ClipboardBackend::kX11, "clipboard read", BuildX11TextFallbackArgv(),
        kClipboardReadTimeout, kMaxClipboardReadBytes, gen, callback,
        [callback, started_on_wayland]() {
          callback(ClipboardPaste{
              .kind = ClipboardPaste::Kind::kUnavailable,
              .error_message = UnavailableClipboardHint(started_on_wayland,
                                                        ClipboardBackend::kX11),
          });
        },
        [callback](std::string_view stdout_data) {
          if (stdout_data.empty()) {
            callback(ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty});
            return;
          }
          callback(ClipboardPaste{
              .kind = ClipboardPaste::Kind::kText,
              .text = std::string{stdout_data},
              .mime_type = "text/plain",
          });
        });
  }

  static KeepAwakeConfig MakeKeepAwakeConfig() {
    KeepAwakeConfig cfg;
    cfg.is_tty = (::isatty(STDOUT_FILENO) == 1);
    return cfg;
  }

  pike::EventLoop& loop_;
  RawTerminal& raw_terminal_;
  KeepAwake keep_awake_;
  pike::ProcDriver clipboard_procs_;
  pike::LifetimeOwner<PosixTerminalPort> lifetime_{this};
  std::optional<pike::OpId> clipboard_op_{};
  std::uint64_t clipboard_generation_{0};
  pike::OpId lifetime_op_{0};
  std::function<void()> drain_signals_{};
  bool suspending_{false};
};

int RunTuiChannelLoop(pike::frontend::SessionChannel& channel,
                      const TuiOptions& options,
                      const std::shared_ptr<TuiSession*>& active_session) {
  auto raw = RawTerminal::Enable();
  if (!raw.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(raw.error()).c_str());
    return 2;
  }

  const TerminalSize init_size = QueryTerminalSize(STDOUT_FILENO);

  pike::EventLoop& loop = channel.Loop();
  const pike::OpId lifetime_op = loop.CreateOp();
  PosixTerminalPort port{loop, *raw, lifetime_op};
  TuiSession session{channel, port, options, init_size.columns, init_size.rows};

  int signal_exit_code = 0;
  pike::Status pumped;
  {
    auto sync_resize = [&session]() {
      const TerminalSize sz = QueryTerminalSize(STDOUT_FILENO);
      session.Resize(sz.columns, sz.rows);
    };
    auto on_terminate = [&session, &signal_exit_code](int signo) {
      if (signal_exit_code == 0) {
        signal_exit_code = 128 + signo;
      }
      session.HandleEof(signal_exit_code);
    };
    TerminalSignalWatcher signal_watcher{
        loop, sync_resize, [&session]() { session.HandleSuspendSignal(); },
        on_terminate};
    if (!signal_watcher.status().has_value()) {
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(signal_watcher.status().error()).c_str());
      return 2;
    }

    session.Start();
    if (active_session) {
      *active_session = &session;
    }

    const pike::Status registered = loop.RegisterFd(
        STDIN_FILENO, EPOLLIN,
        [&session, &signal_watcher, on_terminate](std::uint32_t /*events*/) {
          std::array<char, 4096> buffer{};
          const ssize_t bytes =
              ::read(STDIN_FILENO, buffer.data(), buffer.size());
          if (bytes > 0) {
            session.SendInputBytes(std::string_view(
                buffer.data(), static_cast<std::size_t>(bytes)));
          } else if (bytes == 0 || (errno != EINTR && errno != EAGAIN &&
                                    errno != EWOULDBLOCK)) {
            if (const int term_signo = signal_watcher.DrainPending();
                term_signo != 0) {
              on_terminate(term_signo);
            } else {
              session.HandleEof(bytes == 0 ? 0 : 1);
            }
          }
        });
    if (!registered.has_value()) {
      if (active_session) {
        *active_session = nullptr;
      }
      session.Stop();
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(registered.error()).c_str());
      return 2;
    }

    port.SetDrainSignals([&signal_watcher, on_terminate]() {
      if (const int term_signo = signal_watcher.DrainPending();
          term_signo != 0) {
        on_terminate(term_signo);
      }
    });
    if (const TerminalSize sz = QueryTerminalSize(STDOUT_FILENO);
        sz.columns != init_size.columns || sz.rows != init_size.rows) {
      session.Resize(sz.columns, sz.rows);
    }
    pumped = loop.RunUntil(lifetime_op, pike::EventLoop::Now() + kLifetime);
    (void)loop.RemoveFd(STDIN_FILENO);
    if (signal_exit_code == 0) {
      if (const int term_signo = signal_watcher.DrainPending();
          term_signo != 0) {
        signal_exit_code = 128 + term_signo;
      }
    }
    port.SetDrainSignals({});
  }
  if (active_session) {
    *active_session = nullptr;
  }
  session.Stop();
  if (!pumped.has_value() && !session.ExitRequested()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(pumped.error()).c_str());
    return 1;
  }
  return signal_exit_code != 0 ? signal_exit_code : session.ExitCode();
}

}  // namespace

int RunTui(const TuiOptions& options) {
  // Block terminal lifecycle signals before SessionChannel::Open() spawns
  // OffloadPool or library helper threads so every thread inherits the mask.
  const ScopedTerminalSignalMask early_signal_mask;
  if (!early_signal_mask.blocked()) {
    std::fprintf(stderr, "failed to block terminal lifecycle signals\n");
    return 2;
  }
  auto needs_trust_prompt = std::make_shared<bool>(false);
  auto startup_trust_check = std::make_shared<bool>(true);
  pike::frontend::SessionChannel::Options runtime_options = options.runtime;
  runtime_options.resources.has_ui = true;
  runtime_options.async_mcp_startup = true;
  if (!runtime_options.resources.trust_prompt) {
    runtime_options.resources.trust_prompt =
        [needs_trust_prompt, startup_trust_check](
            std::string_view /*cwd*/,
            const std::vector<pike::config::ProjectTrustOption>& /*choices*/)
        -> std::optional<pike::config::ProjectTrustOption> {
      if (*startup_trust_check) {
        *needs_trust_prompt = true;
      }
      return std::nullopt;
    };
  }
  auto active_session = std::make_shared<TuiSession*>(nullptr);
  auto channel = pike::frontend::SessionChannel::Open(
      std::move(runtime_options),
      [active_session](std::string_view server_name, std::string_view url) {
        if (*active_session != nullptr) {
          (*active_session)->ShowOAuthPrompt(server_name, url);
          return;
        }
        std::fprintf(stderr,
                     "MCP server '%.*s' requires OAuth authorization; open:\n"
                     "%.*s\n",
                     static_cast<int>(server_name.size()), server_name.data(),
                     static_cast<int>(url.size()), url.data());
      });
  *startup_trust_check = false;
  if (!channel.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(channel.error()).c_str());
    return 2;
  }

  TuiOptions controller_options = options;
  if (*needs_trust_prompt) {
    controller_options.prompt_project_trust_on_startup = true;
  }
  return RunTuiChannelLoop(**channel, controller_options, active_session);
}

}  // namespace pike::tui
