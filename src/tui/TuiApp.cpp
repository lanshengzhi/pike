#include "pike/tui/TuiApp.hpp"

#include "TerminalCapabilities.hpp"
#include "TextLayout.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tui/internal/TuiSession.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::chrono::hours kLifetime{24 * 365};
constexpr auto kClipListTimeout = std::chrono::milliseconds{1000};
constexpr auto kClipReadTimeout = std::chrono::milliseconds{2000};
constexpr auto kClipWriteTimeout = std::chrono::milliseconds{3000};
constexpr std::size_t kMaxClipListBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxClipReadBytes = std::size_t{20} * 1024 * 1024;

// ---- Terminal Size & Raw Mode (merged from TerminalSession) ---------------

TerminalSize QueryTerminalSize(int fd) {
  TerminalSize out{80, 24};
  winsize sz{};
  const bool ok = ::ioctl(fd, TIOCGWINSZ, &sz) == 0;
  auto env_pos = [](const char* k) -> int {
    const char* v = std::getenv(k);
    if (!v || !*v) return 0;
    const auto p = ParseIntExact<int>(v);
    return (p && *p > 0 && *p <= 10000) ? *p : 0;
  };
  if (ok && sz.ws_col > 0)
    out.columns = sz.ws_col;
  else if (const int c = env_pos("COLUMNS"); c > 0)
    out.columns = c;
  if (ok && sz.ws_row > 0)
    out.rows = sz.ws_row;
  else if (const int r = env_pos("LINES"); r > 0)
    out.rows = r;
  return out;
}

class RawTerminal {
 public:
  RawTerminal() = default;
  ~RawTerminal() { Restore(); }
  RawTerminal(const RawTerminal&) = delete;
  RawTerminal& operator=(const RawTerminal&) = delete;
  RawTerminal(RawTerminal&& o) noexcept
      : orig_(o.orig_),
        raw_(o.raw_),
        has_orig_(std::exchange(o.has_orig_, false)),
        active_(std::exchange(o.active_, false)) {}
  RawTerminal& operator=(RawTerminal&& o) noexcept {
    if (this != &o) {
      Restore();
      orig_ = o.orig_;
      raw_ = o.raw_;
      has_orig_ = std::exchange(o.has_orig_, false);
      active_ = std::exchange(o.active_, false);
    }
    return *this;
  }

  static pike::Result<RawTerminal> Enable() {
    RawTerminal t;
    if (::tcgetattr(STDIN_FILENO, &t.orig_) != 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        std::string{"cannot read terminal attributes: "} +
                            std::strerror(errno));
    }
    t.raw_ = t.orig_;
    ::cfmakeraw(&t.raw_);
    t.raw_.c_cc[VMIN] = 1;
    t.raw_.c_cc[VTIME] = 0;
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &t.raw_) != 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        std::string{"cannot enable raw terminal mode: "} +
                            std::strerror(errno));
    }
    t.has_orig_ = t.active_ = true;
    return t;
  }

  void Suspend() { Restore(); }
  pike::Status Resume() {
    if (!has_orig_ || active_) return pike::Ok();
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw_) != 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        std::string{"cannot re-enable raw terminal mode: "} +
                            std::strerror(errno));
    }
    active_ = true;
    return pike::Ok();
  }
  // Restores the original attributes even when raw input was already
  // suspended: a SIGKILLed editor may have left termios changed.
  void Restore() {
    active_ = false;
    if (has_orig_) (void)::tcsetattr(STDIN_FILENO, TCSANOW, &orig_);
  }

 private:
  termios orig_{};
  termios raw_{};
  bool has_orig_{false};
  bool active_{false};
};

// ---- Idle-Sleep Inhibitor (merged from KeepAwake) -------------------------

class KeepAwake {
 public:
  explicit KeepAwake(pike::EventLoop& loop) : procs_(loop) {}
  ~KeepAwake() noexcept { Release(); }
  KeepAwake(const KeepAwake&) = delete;
  KeepAwake& operator=(const KeepAwake&) = delete;
  KeepAwake(KeepAwake&&) = delete;
  KeepAwake& operator=(KeepAwake&&) = delete;

  [[nodiscard]] bool held() const noexcept { return held_; }
  void Acquire() {
    if (held_ || ::isatty(STDOUT_FILENO) != 1) return;
    if (const char* raw = std::getenv("PIKE_KEEP_AWAKE"); raw && *raw) {
      const auto l = pike::ToLowerAscii(raw);
      if (l == "0" || l == "false" || l == "off") return;
    }
    held_ = true;
    Spawn(!no_ask_unsupported_);
  }
  void Release() noexcept {
    held_ = false;
    if (const auto op = std::exchange(op_, 0); op != 0) (void)procs_.Cancel(op);
  }

 private:
  static std::optional<const char*> FindExe(const char* a, const char* b) {
    if (::access(a, X_OK) == 0) return a;
    if (::access(b, X_OK) == 0) return b;
    return std::nullopt;
  }

  void Spawn(bool no_ask) {
    const auto inh =
        FindExe("/usr/bin/systemd-inhibit", "/bin/systemd-inhibit");
    const auto slp = FindExe("/usr/bin/sleep", "/bin/sleep");
    if (!inh || !slp) return;
    std::vector<std::string> argv{*inh};
    if (no_ask) argv.emplace_back("--no-ask-password");
    argv.insert(argv.end(),
                {"--what=idle", "--mode=block", "--who=pike",
                 "--why=pike is running a turn", *slp, "2147483647"});
    pike::ProcDriver::SpawnConfig cfg{.retain_output = false};
    auto sp =
        procs_.Spawn(std::move(argv), cfg, {},
                     [this](pike::OpId op, const pike::ProcDriver::Outcome& o) {
                       if (op != op_) return;
                       op_ = 0;
                       if (held_ && with_no_ask_ && !no_ask_unsupported_ &&
                           o.reason == pike::ProcDriver::ExitReason::kExited &&
                           o.exit_code != 0) {
                         no_ask_unsupported_ = true;
                         Spawn(false);
                       }
                     });
    if (sp) {
      op_ = *sp;
      with_no_ask_ = no_ask;
    }
  }

  pike::ProcDriver procs_;
  pike::OpId op_{0};
  bool held_{false};
  bool with_no_ask_{false};
  bool no_ask_unsupported_{false};
};

// ---- Clipboard Helpers ----------------------------------------------------

enum class ClipBackend : std::uint8_t { kNone = 0, kWayland, kX11 };

struct SelectedMime {
  enum class Kind : std::uint8_t { kNone = 0, kImage, kText };
  Kind kind{Kind::kNone};
  std::string raw_target{};
  std::string mime_type{};
};

struct ClipPlan {
  ClipBackend backend{ClipBackend::kNone};
  std::vector<std::string> list_argv{};
  bool x11_fallback{false};
};

bool ContainsIcase(std::string_view hay, std::string_view needle) {
  return pike::ToLowerAscii(hay).find(pike::ToLowerAscii(needle)) !=
         std::string::npos;
}

std::string BaseMime(std::string_view m) {
  const auto semi = m.find(';');
  return pike::ToLowerAscii(
      pike::TrimAscii(semi == std::string_view::npos ? m : m.substr(0, semi)));
}

bool HasUtf8Charset(std::string_view raw) {
  for (std::size_t semi = raw.find(';'); semi != std::string_view::npos;) {
    const auto next = raw.find(';', semi + 1);
    const auto p = next == std::string_view::npos
                       ? raw.substr(semi + 1)
                       : raw.substr(semi + 1, next - semi - 1);
    std::string c;
    for (const char ch : p) {
      if (ch != ' ' && ch != '\t' && ch != '"') {
        c.push_back(pike::ToLowerAsciiChar(ch));
      }
    }
    if (c == "charset=utf-8" || c == "charset=utf8") return true;
    semi = next;
  }
  return false;
}

SelectedMime SelectClipboardMime(std::string_view raw_list) {
  struct Target {
    std::string_view raw;
    std::string base;
  };
  std::vector<Target> norm;
  for (std::size_t pos = 0; pos <= raw_list.size();) {
    const auto nl = raw_list.find('\n', pos);
    const auto line = pike::TrimAscii(nl == std::string_view::npos
                                          ? raw_list.substr(pos)
                                          : raw_list.substr(pos, nl - pos));
    if (!line.empty()) norm.push_back({line, BaseMime(line)});
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  auto find_if = [&](auto&& pred) -> const Target* {
    for (const auto& t : norm) {
      if (pred(t)) return &t;
    }
    return nullptr;
  };
  for (const std::string_view img :
       {"image/png", "image/jpeg", "image/webp", "image/gif"}) {
    if (const auto* h = find_if([&](const auto& t) { return t.base == img; })) {
      return {SelectedMime::Kind::kImage, std::string{h->raw}, h->base};
    }
  }
  auto text = [](std::string_view r) {
    return SelectedMime{SelectedMime::Kind::kText, std::string{r},
                        "text/plain"};
  };
  if (const auto* h = find_if([](const auto& t) {
        return t.base == "text/plain" && HasUtf8Charset(t.raw);
      })) {
    return text(h->raw);
  }
  if (const auto* h = find_if([](const auto& t) {
        return pike::ToLowerAscii(t.raw) == "utf8_string";
      })) {
    return text(h->raw);
  }
  if (const auto* h =
          find_if([](const auto& t) { return t.base == "text/plain"; })) {
    return text(h->raw);
  }
  for (const std::string_view a : {"text", "string"}) {
    if (const auto* h = find_if(
            [&](const auto& t) { return pike::ToLowerAscii(t.raw) == a; })) {
      return text(h->raw);
    }
  }
  return {};
}

std::vector<std::string> ListArgv(ClipBackend b) {
  if (b == ClipBackend::kWayland) return {"wl-paste", "--list-types"};
  if (b == ClipBackend::kX11) {
    return {"xclip", "-selection", "clipboard", "-t", "TARGETS", "-o"};
  }
  return {};
}

ClipPlan PlanClipboard() {
  auto env = [](const char* k) -> std::string_view {
    const char* v = std::getenv(k);
    return v ? std::string_view{v} : std::string_view{};
  };
  const auto wl = env("WAYLAND_DISPLAY");
  const auto sess =
      pike::ToLowerAscii(pike::TrimAscii(env("XDG_SESSION_TYPE")));
  const auto disp = env("DISPLAY");
  const ClipBackend b = (!wl.empty() || sess == "wayland")
                            ? ClipBackend::kWayland
                        : !disp.empty() ? ClipBackend::kX11
                                        : ClipBackend::kNone;
  return b == ClipBackend::kNone
             ? ClipPlan{}
             : ClipPlan{b, ListArgv(b),
                        b == ClipBackend::kWayland && !disp.empty()};
}

std::vector<std::string> ReadArgv(ClipBackend b, const SelectedMime& sel) {
  if (b == ClipBackend::kWayland) {
    return sel.kind == SelectedMime::Kind::kImage
               ? std::vector<std::string>{"wl-paste", "--type", sel.raw_target,
                                          "--no-newline"}
               : std::vector<std::string>{"wl-paste", "--no-newline"};
  }
  if (b == ClipBackend::kX11) {
    return sel.kind == SelectedMime::Kind::kImage
               ? std::vector<std::string>{"xclip", "-selection",   "clipboard",
                                          "-t",    sel.raw_target, "-o"}
               : std::vector<std::string>{"xclip", "-selection", "clipboard",
                                          "-o"};
  }
  return {};
}

std::vector<std::vector<std::string>> ClipboardWriteCandidates() {
  auto env = [](const char* k) -> std::string_view {
    const char* v = std::getenv(k);
    return v ? std::string_view{v} : std::string_view{};
  };
  const auto wl = env("WAYLAND_DISPLAY");
  const auto disp = env("DISPLAY");
  std::vector<std::vector<std::string>> out;
  if (!wl.empty()) {
    out.push_back({"wl-copy"});
  }
  if (!disp.empty()) {
    out.push_back({"xclip", "-selection", "clipboard"});
    out.push_back({"xsel", "--clipboard", "--input"});
  }
  return out;
}

bool IsEmptyClip(ClipBackend b, int code, std::string_view out,
                 std::string_view err) {
  if (code == 0) return out.empty();
  if (b == ClipBackend::kWayland) {
    return ContainsIcase(err, "nothing is copied") ||
           ContainsIcase(err, "no selection");
  }
  return b == ClipBackend::kX11 && (ContainsIcase(err, "target ") ||
                                    ContainsIcase(err, "not available") ||
                                    ContainsIcase(err, "can't convert") ||
                                    ContainsIcase(err, "selection is empty"));
}

std::vector<std::string> SplitShellArgs(std::string_view cmd) {
  std::vector<std::string> out;
  std::string cur;
  char q = '\0';
  for (const char c : cmd) {
    if (q != '\0') {
      if (c == q)
        q = '\0';
      else
        cur.push_back(c);
    } else if (c == '\'' || c == '"') {
      q = c;
    } else if (c == ' ' || c == '\t') {
      if (!cur.empty()) {
        out.push_back(std::move(cur));
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(std::move(cur));
  return out;
}

// ---- Signal Helpers -------------------------------------------------------

class ScopedSigAction {
 public:
  ScopedSigAction(int sig, void (*handler)(int)) noexcept : sig_(sig) {
    struct sigaction act{};
    act.sa_handler = handler;
    sigemptyset(&act.sa_mask);
    saved_ = ::sigaction(sig, &act, &prev_) == 0;
  }
  ~ScopedSigAction() noexcept {
    if (saved_) (void)::sigaction(sig_, &prev_, nullptr);
  }
  ScopedSigAction(const ScopedSigAction&) = delete;
  ScopedSigAction& operator=(const ScopedSigAction&) = delete;
  ScopedSigAction(ScopedSigAction&&) = delete;
  ScopedSigAction& operator=(ScopedSigAction&&) = delete;

 private:
  int sig_{0};
  struct sigaction prev_{};
  bool saved_{false};
};

sigset_t MakeTerminalSignalMask() noexcept {
  sigset_t mask{};
  sigemptyset(&mask);
  for (const int s : {SIGINT, SIGWINCH, SIGTSTP, SIGHUP, SIGTERM, SIGPIPE}) {
    sigaddset(&mask, s);
  }
  return mask;
}

constexpr std::array<int, 3> kManagedTermSignals{SIGINT, SIGTERM, SIGHUP};

class ScopedTerminalSignalMask {
 public:
  ScopedTerminalSignalMask() noexcept : mask_(MakeTerminalSignalMask()) {
    blocked_ = ::pthread_sigmask(SIG_BLOCK, &mask_, &prev_) == 0;
    // SIG_IGN dispositions discard signals without ever queuing them to
    // signalfd (e.g. background launch from a non-job-control shell). Route
    // SIGINT/SIGTERM/SIGHUP to signalfd with SIG_DFL while they are blocked.
    for (std::size_t i = 0; i < kManagedTermSignals.size(); ++i) {
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      action_saved_[i] =
          ::sigaction(kManagedTermSignals[i], &dfl, &prev_actions_[i]) == 0;
    }
  }
  ~ScopedTerminalSignalMask() {
    if (blocked_) {
      // Discard signals that arrived during TUI lifetime/teardown before
      // unblocking, so a pending default action cannot kill the process after
      // the terminal was restored and the exit code chosen.
      sigset_t drain{};
      sigemptyset(&drain);
      for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE})
        sigaddset(&drain, s);
      const timespec zero{0, 0};
      while (::sigtimedwait(&drain, nullptr, &zero) >= 0) {
      }
    }
    // Restore prior dispositions while still masked, then unmask: a signal
    // arriving in between can never see a transient disposition unblocked.
    for (std::size_t i = 0; i < kManagedTermSignals.size(); ++i) {
      if (action_saved_[i]) {
        (void)::sigaction(kManagedTermSignals[i], &prev_actions_[i], nullptr);
      }
    }
    if (blocked_) (void)::pthread_sigmask(SIG_SETMASK, &prev_, nullptr);
  }
  [[nodiscard]] bool blocked() const noexcept { return blocked_; }
  ScopedTerminalSignalMask(const ScopedTerminalSignalMask&) = delete;
  ScopedTerminalSignalMask& operator=(const ScopedTerminalSignalMask&) = delete;
  ScopedTerminalSignalMask(ScopedTerminalSignalMask&&) = delete;
  ScopedTerminalSignalMask& operator=(ScopedTerminalSignalMask&&) = delete;

 private:
  sigset_t mask_{};
  sigset_t prev_{};
  bool blocked_{false};
  std::array<struct sigaction, 3> prev_actions_{};
  std::array<bool, 3> action_saved_{};
};

bool IsTerminationSignalInfo(const signalfd_siginfo& info,
                             bool editor_owns_keyboard) noexcept {
  if (info.ssi_signo == SIGHUP || info.ssi_signo == SIGTERM) return true;
  if (info.ssi_signo == SIGINT) {
    // Only while an external editor owns the terminal is tty line-discipline
    // Ctrl+C (SI_KERNEL, ssi_pid == 0) left for the editor. Otherwise (raw mode
    // has ISIG off; startup has ISIG on before RawTerminal) any SIGINT — kill
    // or tty-injected such as TIOCSIG — is a managed exit 130.
    if (!editor_owns_keyboard) return true;
    return !(info.ssi_code == SI_KERNEL && info.ssi_pid == 0);
  }
  return false;
}

class TerminalSignalWatcher {
 public:
  TerminalSignalWatcher(pike::EventLoop& loop,
                        std::move_only_function<void()> on_resize,
                        std::move_only_function<void()> on_suspend,
                        std::move_only_function<void(int)> on_terminate,
                        std::function<bool()> editor_owns_keyboard)
      : loop_(loop),
        mask_(MakeTerminalSignalMask()),
        editor_owns_keyboard_(std::move(editor_owns_keyboard)) {
    // RunTui's ScopedTerminalSignalMask already blocks these signals for the
    // process (and workers) before this watcher runs; keep one mask owner.
    fd_.Reset(::signalfd(-1, &mask_, SFD_NONBLOCK | SFD_CLOEXEC));
    if (!fd_) {
      status_ =
          pike::Fail(pike::ErrorCode::kIoError,
                     std::string{"signalfd failed: "} + std::strerror(errno));
      return;
    }
    const int raw_fd = fd_.Get();
    if (auto reg = loop.RegisterFd(
            raw_fd, EPOLLIN,
            [raw_fd, on_resize = std::move(on_resize),
             on_suspend = std::move(on_suspend),
             on_terminate = std::move(on_terminate),
             editor_owns = editor_owns_keyboard_](std::uint32_t) mutable {
              bool winch = false, tstp = false;
              int term = 0;
              const bool editor_kb = editor_owns && editor_owns();
              signalfd_siginfo info{};
              while (::read(raw_fd, &info, sizeof(info)) ==
                     static_cast<ssize_t>(sizeof(info))) {
                if (IsTerminationSignalInfo(info, editor_kb)) {
                  if (term == 0) term = static_cast<int>(info.ssi_signo);
                } else if (info.ssi_signo == SIGTSTP) {
                  tstp = true;
                } else if (info.ssi_signo == SIGWINCH) {
                  winch = true;
                }
              }
              if (term != 0) {
                if (on_terminate) on_terminate(term);
              } else if (tstp) {
                if (on_suspend) on_suspend();
              } else if (winch && on_resize) {
                on_resize();
              }
            });
        !reg) {
      (void)fd_.Close();
      status_ = std::move(reg);
    }
  }
  ~TerminalSignalWatcher() {
    if (fd_.Valid()) {
      (void)loop_.RemoveFd(fd_.Get());
      (void)fd_.Close();
    }
  }
  [[nodiscard]] const pike::Status& status() const noexcept { return status_; }
  [[nodiscard]] int DrainPending() const noexcept {
    if (!fd_) return 0;
    int term = 0;
    const bool editor_kb = editor_owns_keyboard_ && editor_owns_keyboard_();
    signalfd_siginfo info{};
    while (::read(fd_.Get(), &info, sizeof(info)) ==
           static_cast<ssize_t>(sizeof(info))) {
      if (IsTerminationSignalInfo(info, editor_kb) && term == 0) {
        term = static_cast<int>(info.ssi_signo);
      }
    }
    return term;
  }
  TerminalSignalWatcher(const TerminalSignalWatcher&) = delete;
  TerminalSignalWatcher& operator=(const TerminalSignalWatcher&) = delete;
  TerminalSignalWatcher(TerminalSignalWatcher&&) = delete;
  TerminalSignalWatcher& operator=(TerminalSignalWatcher&&) = delete;

 private:
  pike::EventLoop& loop_;
  sigset_t mask_{};
  std::function<bool()> editor_owns_keyboard_{};
  pike::UniqueFd fd_{};
  pike::Status status_{pike::Ok()};
};

// Terminates an editor child and its descendant tree. The editor shares
// Pike's process group for native job control (like Pi's editor spawn,
// ADR-0014), so group-wide kill cannot be used without killing Pike. Snapshot
// the /proc child/pgid tree before killing the leader (so orphans cannot
// reparent away from us mid-walk), then kill the leader and every descendant
// pid plus any non-shared process groups (wrappers that spawn an editor child
// without exec).
void KillEditorProcessTree(pid_t root_pid) {
  if (root_pid <= 1) return;
  struct ProcInfo {
    pid_t pid{0};
    pid_t ppid{0};
    pid_t pgrp{0};
  };
  auto next_token = [](std::string_view& rest, std::string_view& tok) {
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    if (rest.empty()) return false;
    const auto sp = rest.find(' ');
    tok = rest.substr(0, sp);
    rest =
        sp == std::string_view::npos ? std::string_view{} : rest.substr(sp + 1);
    return true;
  };

  std::vector<ProcInfo> procs;
  {
    std::unique_ptr<DIR, int (*)(DIR*)> dir{::opendir("/proc"), &::closedir};
    if (dir) {
      while (const dirent* ent = ::readdir(dir.get())) {
        const std::string_view name{ent->d_name};
        pid_t pid = 0;
        const auto [ptr, ec] =
            std::from_chars(name.data(), name.data() + name.size(), pid);
        if (ec != std::errc{} || ptr != name.data() + name.size() || pid <= 1) {
          continue;
        }
        auto stat =
            pike::ReadFileToString("/proc/" + std::to_string(pid) + "/stat");
        if (!stat.has_value()) continue;
        const auto close_paren = stat->rfind(')');
        if (close_paren == std::string::npos ||
            close_paren + 2 >= stat->size()) {
          continue;
        }
        std::string_view rest{stat->data() + close_paren + 1,
                              stat->size() - (close_paren + 1)};
        std::string_view state_tok, ppid_tok, pgrp_tok;
        if (!next_token(rest, state_tok) || !next_token(rest, ppid_tok) ||
            !next_token(rest, pgrp_tok)) {
          continue;
        }
        ProcInfo info{};
        info.pid = pid;
        if (std::from_chars(ppid_tok.data(), ppid_tok.data() + ppid_tok.size(),
                            info.ppid)
                    .ec != std::errc{} ||
            std::from_chars(pgrp_tok.data(), pgrp_tok.data() + pgrp_tok.size(),
                            info.pgrp)
                    .ec != std::errc{}) {
          continue;
        }
        procs.push_back(info);
      }
    }
  }

  const pid_t self = ::getpid();
  std::vector<pid_t> descendant_pids;
  std::vector<pid_t> target_pgids;
  for (const auto& p : procs) {
    if (p.pid == root_pid) target_pgids.push_back(p.pgrp);
  }
  std::vector<pid_t> frontier{root_pid};
  for (std::size_t head = 0; head < frontier.size(); ++head) {
    const pid_t cur = frontier[head];
    for (const auto& p : procs) {
      if (p.ppid != cur || p.pid == self || p.pid == root_pid) continue;
      bool seen = false;
      for (const pid_t prev : frontier) {
        if (prev == p.pid) {
          seen = true;
          break;
        }
      }
      if (seen) continue;
      frontier.push_back(p.pid);
      descendant_pids.push_back(p.pid);
      target_pgids.push_back(p.pgrp);
    }
  }

  (void)::kill(root_pid, SIGKILL);
  const pid_t my_pgid = ::getpgrp();
  for (const pid_t pgid : target_pgids) {
    // Never signal Pike's own group; only groups the editor created itself.
    if (pgid > 1 && pgid != my_pgid) (void)::kill(-pgid, SIGKILL);
  }
  for (const pid_t pid : descendant_pids) {
    if (pid > 1 && pid != self) (void)::kill(pid, SIGKILL);
  }
}

// Runs one external editor child without blocking the EventLoop: reaps via
// pidfd readiness (or a bounded timer poll when pidfd is unavailable), keeps
// signals flowing through signalfd, and never applies partial editor text
// once cancelled. Draft temporaries are removed on every completion path.
class ExternalEditorSession final
    : public std::enable_shared_from_this<ExternalEditorSession> {
 public:
  static pike::Result<std::shared_ptr<ExternalEditorSession>> Start(
      pike::EventLoop& loop, RawTerminal& raw, std::string_view editor_cmd,
      std::string_view initial_text, pike::OpId done_op) {
    auto parts = SplitShellArgs(editor_cmd);
    if (parts.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid external editor command");
    }
    std::string dir = "/tmp/pike-editor-XXXXXX";
    if (::mkdtemp(dir.data()) == nullptr) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create temp dir for external editor");
    }
    const std::string file = dir + "/prompt.md";
    bool wrote_ok = false;
    if (auto f = pike::OpenFile(file.c_str(), "wb")) {
      const std::size_t n =
          std::fwrite(initial_text.data(), 1, initial_text.size(), f.get());
      wrote_ok = (n == initial_text.size()) && pike::CloseFile(f) == 0;
    }
    if (!wrote_ok) {
      RemoveDir(dir);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create temp file for external editor");
    }

    std::vector<std::string> args = std::move(parts);
    args.push_back(file);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    raw.Suspend();
    const pid_t parent_pid = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      for (const int s :
           {SIGINT, SIGQUIT, SIGTSTP, SIGWINCH, SIGHUP, SIGTERM, SIGPIPE}) {
        (void)::sigaction(s, &dfl, nullptr);
      }
      sigset_t empty{};
      sigemptyset(&empty);
      (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
      (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (::getppid() != parent_pid) _exit(127);
      ::execvp(argv[0], argv.data());
      _exit(127);
    }
    if (pid < 0) {
      (void)raw.Resume();
      RemoveDir(dir);
      return pike::Fail(pike::ErrorCode::kIoError,
                        std::string{"failed to start external editor: "} +
                            std::strerror(errno));
    }

    auto session = std::make_shared<ExternalEditorSession>(
        loop, raw, pid, std::move(dir), file, done_op);
    session->pidfd_.Reset(OpenPidfd(pid));
    if (session->pidfd_.Valid()) {
      const int pfd = session->pidfd_.Get();
      std::weak_ptr<ExternalEditorSession> weak = session;
      if (auto reg = loop.RegisterFd(pfd, EPOLLIN,
                                     [weak](std::uint32_t) {
                                       if (auto self = weak.lock())
                                         self->ReapAndFinish();
                                     });
          reg.has_value()) {
        session->pid_registered_ = true;
      }
    }
    if (!session->pid_registered_) {
      session->pidfd_.Reset();
      session->ScheduleRetry();
    }
    return session;
  }

  ExternalEditorSession(pike::EventLoop& loop, RawTerminal& raw, pid_t pid,
                        std::string dir, std::string file, pike::OpId done_op)
      : loop_(loop),
        raw_(raw),
        pid_(pid),
        dir_(std::move(dir)),
        file_(std::move(file)),
        done_op_(done_op) {}

  ExternalEditorSession(const ExternalEditorSession&) = delete;
  ExternalEditorSession& operator=(const ExternalEditorSession&) = delete;
  ExternalEditorSession(ExternalEditorSession&&) = delete;
  ExternalEditorSession& operator=(ExternalEditorSession&&) = delete;

  ~ExternalEditorSession() {
    retry_timer_.Cancel();
    if (pid_registered_) {
      (void)loop_.RemoveFd(pidfd_.Get());
      pid_registered_ = false;
    }
    pidfd_.Reset();
    if (!reaped_ && pid_ > 0) {
      KillEditorProcessTree(pid_);
      int st = 0;
      (void)::waitpid(pid_, &st, WNOHANG);
    }
    RemoveDir(dir_);
    if (done_op_ != 0) loop_.Complete(done_op_);
  }

  void SetOnDone(std::function<void(pike::Result<std::string>)> on_done) {
    on_done_ = std::move(on_done);
  }

  [[nodiscard]] bool done() const noexcept { return done_; }

  // Kills the editor and discards its edits. On signal exit unsaved text in
  // the editor is explicitly expendable (L6 Q112); keeping cleanup bounded
  // is what lets Pike restore the terminal at once.
  void CancelForExit() {
    cancelled_ = true;
    on_done_ = nullptr;
    if (!reaped_ && pid_ > 0) KillEditorProcessTree(pid_);
    ReapAndFinish();
  }

 private:
  static int OpenPidfd(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, O_NONBLOCK));
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
  }

  static void RemoveDir(const std::string& dir) noexcept {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  void ScheduleRetry() {
    std::weak_ptr<ExternalEditorSession> weak = weak_from_this();
    retry_timer_.ScheduleAfter(loop_, pike::EventLoop::Milliseconds{20},
                               [weak] {
                                 if (auto self = weak.lock())
                                   self->ReapAndFinish();
                               });
  }

  void ReapAndFinish() {
    if (done_) return;
    if (!reaped_ && pid_ > 0) {
      int st = 0;
      pid_t r = 0;
      do {
        r = ::waitpid(pid_, &st, WNOHANG);
      } while (r < 0 && errno == EINTR);
      if (r == pid_) {
        reaped_ = true;
        exit_status_ = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
      } else if (r < 0 && errno == ECHILD) {
        reaped_ = true;
        exit_status_ = -1;
      }
    }
    if (!reaped_) {
      if (!pid_registered_) ScheduleRetry();
      return;
    }
    Finish();
  }

  void Finish() {
    if (done_) return;
    done_ = true;
    auto self = shared_from_this();
    if (pid_registered_) {
      (void)loop_.RemoveFd(pidfd_.Get());
      pid_registered_ = false;
    }
    pidfd_.Reset();
    retry_timer_.Cancel();

    pike::Result<std::string> result =
        pike::Fail(pike::ErrorCode::kCancelled, "external editor cancelled");
    if (!cancelled_) {
      const pike::Status resumed = raw_.Resume();
      if (!resumed) {
        result = pike::Fail(resumed.error().code, resumed.error().message);
      } else if (exit_status_ == 0) {
        if (auto c = pike::ReadFileToString(file_)) {
          if (c->ends_with('\n')) c->pop_back();
          result = std::move(*c);
        } else {
          result = pike::Fail(pike::ErrorCode::kIoError,
                              "failed to read external editor output");
        }
      } else {
        result = pike::Fail(
            pike::ErrorCode::kIoError,
            "external editor exited with code " + std::to_string(exit_status_));
      }
    }
    RemoveDir(dir_);
    dir_.clear();
    file_.clear();
    if (done_op_ != 0) loop_.Complete(done_op_);
    auto cb = std::exchange(on_done_, {});
    if (cb && !cancelled_) cb(std::move(result));
  }

  pike::EventLoop& loop_;
  RawTerminal& raw_;
  pid_t pid_{-1};
  pike::UniqueFd pidfd_{};
  bool pid_registered_{false};
  bool reaped_{false};
  int exit_status_{-1};
  bool cancelled_{false};
  bool done_{false};
  std::string dir_{};
  std::string file_{};
  pike::OpId done_op_{0};
  std::function<void(pike::Result<std::string>)> on_done_{};
  pike::ScopedLoopTimer retry_timer_{};
};

// ---- PosixTerminalPort ----------------------------------------------------

class PosixTerminalPort final : public TerminalPort {
 public:
  PosixTerminalPort(pike::EventLoop& loop, RawTerminal& raw,
                    pike::OpId lifetime_op)
      : loop_(loop),
        raw_(raw),
        keep_awake_(loop),
        clip_procs_(loop),
        lifetime_op_(lifetime_op) {}

  void WriteOutput(std::string_view bytes) override {
    for (std::size_t off = 0; off < bytes.size();) {
      const ssize_t n =
          ::write(STDOUT_FILENO, bytes.data() + off, bytes.size() - off);
      if (n < 0) {
        if (errno == EINTR) continue;
        return;
      }
      off += static_cast<std::size_t>(n);
    }
  }

  [[nodiscard]] std::optional<TerminalSize> QuerySize() const override {
    return QueryTerminalSize(STDOUT_FILENO);
  }

  void ReadClipboardAsync(
      std::function<void(ClipboardPaste)> callback) override {
    if (!callback) return;
    const auto plan = PlanClipboard();
    if (plan.backend == ClipBackend::kNone) {
      clip_slot_.Cancel();
      callback({.kind = ClipboardPaste::Kind::kUnavailable,
                .error_message = "no Wayland or X11 display detected"});
      return;
    }
    clip_slot_.Start(
        loop_,
        [&p = clip_procs_, plan](pike::CancelToken tok) {
          return ReadClipboardTask(p, plan, std::move(tok));
        },
        std::move(callback));
  }

  void WriteClipboardAsync(
      std::string text, std::function<void(pike::Status)> callback) override {
    auto candidates = ClipboardWriteCandidates();
    if (candidates.empty()) {
      clip_write_slot_.Cancel();
      if (callback) {
        callback(pike::Fail(pike::ErrorCode::kNotFound,
                            "no Wayland or X11 display detected"));
      }
      return;
    }
    clip_write_slot_.Start(
        loop_,
        [&p = clip_procs_, candidates = std::move(candidates),
         text = std::move(text)](pike::CancelToken tok) mutable {
          return WriteClipboardTask(p, std::move(candidates), std::move(text),
                                    std::move(tok));
        },
        std::move(callback));
  }

  void EditExternallyAsync(
      std::string_view editor_cmd, std::string_view initial_text,
      std::function<void(pike::Result<std::string>)> on_done) override {
    if (exiting_ || editor_ != nullptr) {
      if (on_done) {
        on_done(pike::Fail(pike::ErrorCode::kCancelled,
                           "external editor already active or exiting"));
      }
      return;
    }
    // Stop reading terminal input on the loop while the editor owns it.
    if (auto st = loop_.ModifyFd(STDIN_FILENO, 0); st.has_value()) {
      stdin_suspended_ = true;
    }
    const pike::OpId done_op = loop_.CreateOp();
    auto session = ExternalEditorSession::Start(loop_, raw_, editor_cmd,
                                                initial_text, done_op);
    if (!session.has_value()) {
      loop_.Complete(done_op);
      ResumeStdinAfterEditor();
      if (on_done) {
        on_done(pike::Fail(session.error().code, session.error().message));
      }
      return;
    }
    editor_ = std::move(*session);
    active_editor_done_op_ = done_op;
    std::weak_ptr<ExternalEditorSession> session_weak = editor_;
    editor_->SetOnDone([this, session_weak, on_done = std::move(on_done)](
                           pike::Result<std::string> result) mutable {
      if (editor_ && editor_.get() == session_weak.lock().get()) {
        editor_.reset();
        active_editor_done_op_ = 0;
      }
      ResumeStdinAfterEditor();
      if (on_done) {
        auto cb = std::move(on_done);
        cb(std::move(result));
      }
    });
  }

  [[nodiscard]] bool ExternalEditorActive() const noexcept {
    return editor_ != nullptr && !editor_->done();
  }

  // Bounded editor cleanup on exit: the editor child was already signalled
  // SIGKILL by RequestExit/CancelForExit, so pump until reaped and its draft
  // directory removed (or the 500 ms bound expires). Never resumes raw input.
  void FinishEditorForExit() {
    exiting_ = true;
    if (editor_) editor_->CancelForExit();
    if (active_editor_done_op_ != 0 &&
        !loop_.IsComplete(active_editor_done_op_) && !loop_.IsPumping()) {
      (void)loop_.RunUntil(
          active_editor_done_op_,
          pike::EventLoop::Now() + pike::EventLoop::Milliseconds{500});
    }
    if (editor_ && editor_->done()) editor_.reset();
    if (!editor_) active_editor_done_op_ = 0;
  }

  void SetKeepAwake(bool active) override {
    active ? keep_awake_.Acquire() : keep_awake_.Release();
  }

  void Notify(std::string_view message) override {
    if (const auto s =
            FormatNotification(message, ::isatty(STDOUT_FILENO) == 1);
        !s.empty()) {
      WriteOutput(s);
    }
  }

  void SetDrainSignals(std::function<void()> fn) {
    drain_signals_ = std::move(fn);
  }

  void SuspendProcess() override {
    if (suspending_) return;
    suspending_ = true;
    const bool editor_active = ExternalEditorActive();
    const bool was_ka = keep_awake_.held();
    keep_awake_.Release();
    if (!editor_active) raw_.Suspend();
    {
      ScopedSigAction ign_int(SIGINT, SIG_IGN);
      ScopedSigAction dfl_tstp(SIGTSTP, SIG_DFL);
      sigset_t ts{}, prev{};
      sigemptyset(&ts);
      sigaddset(&ts, SIGTSTP);
      const bool unblocked = ::pthread_sigmask(SIG_UNBLOCK, &ts, &prev) == 0;
      (void)::kill(0, SIGTSTP);
      if (unblocked) (void)::pthread_sigmask(SIG_SETMASK, &prev, nullptr);
    }
    if (auto drain = drain_signals_) drain();
    if (!editor_active && !exiting_) (void)raw_.Resume();
    if (was_ka) keep_awake_.Acquire();
    suspending_ = false;
  }

  void RequestExit(int) override {
    exiting_ = true;
    keep_awake_.Release();
    if (editor_) editor_->CancelForExit();
    if (lifetime_op_ != 0) loop_.Complete(lifetime_op_);
  }

 private:
  void ResumeStdinAfterEditor() {
    if (!stdin_suspended_) return;
    stdin_suspended_ = false;
    if (!exiting_) (void)loop_.ModifyFd(STDIN_FILENO, EPOLLIN);
  }
  static std::string UnavailableHint(bool started_wl, ClipBackend b) {
    if (started_wl && b == ClipBackend::kX11) {
      return "clipboard utility unavailable (install wl-clipboard, xclip, or "
             "xsel)";
    }
    return b == ClipBackend::kWayland
               ? "clipboard utility unavailable (install wl-clipboard)"
               : "clipboard utility unavailable (install xclip or xsel)";
  }

  static ClipboardPaste MakeOutcomeError(const pike::ProcDriver::Outcome& o,
                                         std::string_view ctx) {
    if (o.reason == pike::ProcDriver::ExitReason::kTimeout) {
      return {.kind = ClipboardPaste::Kind::kError,
              .error_message = std::string{ctx} + " timed out"};
    }
    if (o.reason == pike::ProcDriver::ExitReason::kUnknown) {
      return {.kind = ClipboardPaste::Kind::kError,
              .error_message = std::string{ctx} + " exit status is unknown"};
    }
    if (o.reason == pike::ProcDriver::ExitReason::kSignaled) {
      return {.kind = ClipboardPaste::Kind::kError,
              .error_message = std::string{ctx} + " terminated by signal " +
                               std::to_string(o.term_signal)};
    }
    const auto first = FirstLineTrimmed(o.stderr_data);
    return {.kind = ClipboardPaste::Kind::kError,
            .error_message = first.empty()
                                 ? (std::string{ctx} + " exited with code " +
                                    std::to_string(o.exit_code))
                                 : std::string{first}};
  }

  static auto AwaitClip(pike::ProcDriver& procs, std::vector<std::string> argv,
                        std::chrono::milliseconds timeout,
                        std::size_t max_bytes, pike::CancelToken tok) {
    return pike::AwaitAsyncOp<pike::Result<pike::ProcDriver::Outcome>>(
        [&procs, argv = std::move(argv), timeout,
         max_bytes](auto on_done) mutable -> pike::AsyncOp {
          pike::ProcDriver::SpawnConfig cfg{
              .max_output_bytes = max_bytes,
              .retain_output = true,
              .deadline = pike::EventLoop::Now() + timeout,
              .termination_grace = pike::EventLoop::Milliseconds{0},
              .working_directory = "/",
          };
          auto sp = procs.Spawn(
              std::move(argv), std::move(cfg),
              [](pike::ProcDriver::Stream, std::string_view) {},
              [cb = on_done](pike::OpId,
                             const pike::ProcDriver::Outcome& o) mutable {
                cb(o);
              });
          if (!sp) {
            on_done(pike::Fail(sp.error().code, sp.error().message));
            return {};
          }
          return {*sp, [&procs, op = *sp]() { (void)procs.Cancel(op); }};
        },
        []() -> pike::Result<pike::ProcDriver::Outcome> {
          return pike::ProcDriver::Outcome{
              .reason = pike::ProcDriver::ExitReason::kCancelled};
        },
        std::move(tok));
  }

  static std::optional<ClipboardPaste> CheckOutcome(
      const pike::Result<pike::ProcDriver::Outcome>& r, ClipBackend b,
      std::string_view ctx) {
    if (!r) {
      return ClipboardPaste{
          .kind = ClipboardPaste::Kind::kError,
          .error_message = std::string{pike::ErrorCodeName(r.error().code)} +
                           ": " + r.error().message};
    }
    if (r->reason != pike::ProcDriver::ExitReason::kExited) {
      return MakeOutcomeError(*r, ctx);
    }
    if (r->exit_code != 0) {
      return IsEmptyClip(b, r->exit_code, r->stdout_data, r->stderr_data)
                 ? ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty}
                 : MakeOutcomeError(*r, ctx);
    }
    if (r->stdout_truncated) {
      return ClipboardPaste{
          .kind = ClipboardPaste::Kind::kError,
          .error_message = "clipboard content exceeds 20 MB limit"};
    }
    return std::nullopt;
  }

  static ClipboardPaste MakePayload(std::string_view data,
                                    const SelectedMime& sel) {
    if (data.empty()) return {.kind = ClipboardPaste::Kind::kEmpty};
    if (sel.kind == SelectedMime::Kind::kImage) {
      const auto* p = reinterpret_cast<const std::uint8_t*>(data.data());
      return {.kind = ClipboardPaste::Kind::kImage,
              .bytes = {p, p + data.size()},
              .mime_type = sel.mime_type};
    }
    return {.kind = ClipboardPaste::Kind::kText,
            .text = std::string{data},
            .mime_type = sel.mime_type};
  }

  static pike::Task<ClipboardPaste> ReadClipboardTask(pike::ProcDriver& procs,
                                                      ClipPlan plan,
                                                      pike::CancelToken tok) {
    const bool started_wl = plan.backend == ClipBackend::kWayland;
    ClipBackend b = plan.backend;
    auto probe = co_await AwaitClip(procs, std::move(plan.list_argv),
                                    kClipListTimeout, kMaxClipListBytes, tok);
    if (probe && probe->reason == pike::ProcDriver::ExitReason::kSpawnFailed &&
        b == ClipBackend::kWayland && plan.x11_fallback) {
      b = ClipBackend::kX11;
      probe = co_await AwaitClip(procs, ListArgv(b), kClipListTimeout,
                                 kMaxClipListBytes, tok);
    }
    if (probe && probe->reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
      if (b == ClipBackend::kX11) {
        auto xsel =
            co_await AwaitClip(procs, {"xsel", "--clipboard", "--output"},
                               kClipReadTimeout, kMaxClipReadBytes, tok);
        if (xsel &&
            xsel->reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
          co_return ClipboardPaste{
              .kind = ClipboardPaste::Kind::kUnavailable,
              .error_message = UnavailableHint(started_wl, b)};
        }
        if (auto err = CheckOutcome(xsel, b, "clipboard read")) {
          co_return std::move(*err);
        }
        co_return MakePayload(xsel->stdout_data,
                              {SelectedMime::Kind::kText, {}, "text/plain"});
      }
      co_return ClipboardPaste{.kind = ClipboardPaste::Kind::kUnavailable,
                               .error_message = UnavailableHint(started_wl, b)};
    }
    if (auto err = CheckOutcome(probe, b, "clipboard probe")) {
      co_return std::move(*err);
    }
    const auto sel = SelectClipboardMime(probe->stdout_data);
    if (sel.kind == SelectedMime::Kind::kNone) {
      co_return ClipboardPaste{.kind = ClipboardPaste::Kind::kEmpty};
    }
    auto rd = co_await AwaitClip(procs, ReadArgv(b, sel), kClipReadTimeout,
                                 kMaxClipReadBytes, tok);
    if (rd && rd->reason == pike::ProcDriver::ExitReason::kExited &&
        rd->exit_code != 0 && b == ClipBackend::kX11 &&
        sel.kind == SelectedMime::Kind::kText && !sel.raw_target.empty()) {
      // NOTE: keep the argv out of the co_await expression; GCC 14 ICEs
      // (gimple_add_tmp_var) on a braced-init temporary inside an awaited
      // assignment in this coroutine.
      const std::vector<std::string> retry_argv = {
          "xclip", "-selection", "clipboard", "-t", sel.raw_target, "-o"};
      rd = co_await AwaitClip(procs, retry_argv, kClipReadTimeout,
                              kMaxClipReadBytes, tok);
    }
    if (rd && rd->reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
      co_return ClipboardPaste{.kind = ClipboardPaste::Kind::kUnavailable,
                               .error_message = UnavailableHint(started_wl, b)};
    }
    if (auto err = CheckOutcome(rd, b, "clipboard read")) {
      co_return std::move(*err);
    }
    co_return MakePayload(rd->stdout_data, sel);
  }

  struct ClipWriteBuf {
    std::string data;
    std::size_t offset{0};
    bool done{false};
  };

  static void DrainClipStdin(pike::ProcDriver& procs, pike::OpId op,
                             ClipWriteBuf& buf) {
    if (buf.done) return;
    while (buf.offset < buf.data.size()) {
      const std::string_view rem{buf.data.data() + buf.offset,
                                 buf.data.size() - buf.offset};
      auto wr = procs.WriteStdin(op, rem);
      if (!wr) {
        buf.done = true;
        (void)procs.CloseStdin(op);
        return;
      }
      buf.offset += *wr;
      if (*wr < rem.size()) {
        return;
      }
    }
    buf.done = true;
    (void)procs.CloseStdin(op);
  }

  static auto AwaitClipWrite(pike::ProcDriver& procs,
                             std::vector<std::string> cmd_argv,
                             std::string payload,
                             std::chrono::milliseconds timeout,
                             pike::CancelToken tok) {
    // Redirect stdout/stderr to /dev/null before exec so clipboard daemons
    // (wl-copy, xclip, xsel) do not inherit ProcDriver's output pipes.
    std::vector<std::string> argv{"/bin/sh", "-c",
                                  "exec \"$@\" >/dev/null 2>&1", "_"};
    argv.insert(argv.end(), std::make_move_iterator(cmd_argv.begin()),
                std::make_move_iterator(cmd_argv.end()));
    return pike::AwaitAsyncOp<pike::Result<pike::ProcDriver::Outcome>>(
        [&procs, argv = std::move(argv), payload = std::move(payload),
         timeout](auto on_done) mutable -> pike::AsyncOp {
          pike::ProcDriver::SpawnConfig cfg{
              .max_output_bytes = 0,
              .retain_output = false,
              .stdin_pipe = true,
              .deadline = pike::EventLoop::Now() + timeout,
              .termination_grace = pike::EventLoop::Milliseconds{0},
              .working_directory = "/",
          };
          auto buf = std::make_shared<ClipWriteBuf>(
              ClipWriteBuf{.data = std::move(payload)});
          auto sp = procs.Spawn(
              std::move(argv), std::move(cfg),
              [](pike::ProcDriver::Stream, std::string_view) {},
              [cb = on_done](pike::OpId,
                             const pike::ProcDriver::Outcome& o) mutable {
                cb(o);
              });
          if (!sp) {
            on_done(pike::Fail(sp.error().code, sp.error().message));
            return {};
          }
          const pike::OpId op = *sp;
          if (!buf->data.empty()) {
            (void)procs.SetStdinWritableCallback(
                op, [&procs, buf](pike::OpId id) {
                  DrainClipStdin(procs, id, *buf);
                });
          }
          DrainClipStdin(procs, op, *buf);
          return {op, [&procs, op, buf]() {
                    buf->done = true;
                    (void)procs.Cancel(op);
                  }};
        },
        []() -> pike::Result<pike::ProcDriver::Outcome> {
          return pike::ProcDriver::Outcome{
              .reason = pike::ProcDriver::ExitReason::kCancelled};
        },
        std::move(tok));
  }

  static pike::Task<pike::Status> WriteClipboardTask(
      pike::ProcDriver& procs, std::vector<std::vector<std::string>> candidates,
      std::string text, pike::CancelToken tok) {
    if (candidates.empty()) {
      co_return pike::Fail(pike::ErrorCode::kNotFound,
                           "no Wayland or X11 display detected");
    }
    pike::Status last_err =
        pike::Fail(pike::ErrorCode::kNotFound, "clipboard utility unavailable");
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (tok.IsCancelled()) {
        co_return pike::Fail(pike::ErrorCode::kCancelled,
                             "clipboard write cancelled");
      }
      const std::string tool = candidates[i].front();
      std::string payload = text;
      auto res =
          co_await AwaitClipWrite(procs, std::move(candidates[i]),
                                  std::move(payload), kClipWriteTimeout, tok);
      if (!res) {
        last_err = pike::Fail(res.error().code, res.error().message);
        continue;
      }
      if (res->reason == pike::ProcDriver::ExitReason::kCancelled) {
        co_return pike::Fail(pike::ErrorCode::kCancelled,
                             "clipboard write cancelled");
      }
      if (res->reason == pike::ProcDriver::ExitReason::kExited &&
          res->exit_code == 0) {
        co_return pike::Ok();
      }
      if (res->reason == pike::ProcDriver::ExitReason::kTimeout) {
        last_err = pike::Fail(pike::ErrorCode::kTimeout, tool + " timed out");
      } else if (res->reason == pike::ProcDriver::ExitReason::kSpawnFailed ||
                 (res->reason == pike::ProcDriver::ExitReason::kExited &&
                  res->exit_code == 127)) {
        last_err =
            pike::Fail(pike::ErrorCode::kNotFound, tool + " unavailable");
      } else if (res->reason == pike::ProcDriver::ExitReason::kSignaled) {
        last_err = pike::Fail(
            pike::ErrorCode::kIoError,
            tool + " terminated by signal " + std::to_string(res->term_signal));
      } else if (res->reason == pike::ProcDriver::ExitReason::kUnknown) {
        last_err = pike::Fail(pike::ErrorCode::kIoError,
                              tool + " exit status is unknown");
      } else {
        last_err = pike::Fail(
            pike::ErrorCode::kIoError,
            tool + " exited with code " + std::to_string(res->exit_code));
      }
    }
    co_return last_err;
  }

  pike::EventLoop& loop_;
  RawTerminal& raw_;
  KeepAwake keep_awake_;
  pike::ProcDriver clip_procs_;
  pike::ActiveTaskSlot clip_slot_{};
  pike::ActiveTaskSlot clip_write_slot_{};
  pike::OpId lifetime_op_{0};
  std::function<void()> drain_signals_{};
  std::shared_ptr<ExternalEditorSession> editor_{};
  pike::OpId active_editor_done_op_{0};
  bool stdin_suspended_{false};
  bool exiting_{false};
  bool suspending_{false};
};

int RunTuiChannelLoop(pike::frontend::SessionChannel& channel,
                      const TuiOptions& options,
                      const std::shared_ptr<TuiSession*>& active_session) {
  auto raw = RawTerminal::Enable();
  if (!raw) {
    std::fprintf(stderr, "%s\n", pike::FormatError(raw.error()).c_str());
    return 2;
  }
  const auto init_sz = QueryTerminalSize(STDOUT_FILENO);
  auto& loop = channel.Loop();
  const auto lifetime_op = loop.CreateOp();
  PosixTerminalPort port{loop, *raw, lifetime_op};
  TuiSession session{channel, port, options, init_sz.columns, init_sz.rows};

  pike::Status pumped;
  bool pump_failed = false;
  {
    auto on_term = [&session](int signo) {
      session.HandleTerminateSignal(signo);
    };
    TerminalSignalWatcher watcher{
        loop,
        [&session]() {
          const auto sz = QueryTerminalSize(STDOUT_FILENO);
          session.Resize(sz.columns, sz.rows);
        },
        [&session]() { session.HandleSuspendSignal(); }, on_term,
        [&port]() { return port.ExternalEditorActive(); }};
    if (!watcher.status()) {
      std::fprintf(stderr, "%s\n",
                   pike::FormatError(watcher.status().error()).c_str());
      return 2;
    }
    pike::ScopedLoopTimer eof_timer{loop};
    session.Start();
    if (active_session) *active_session = &session;
    if (auto reg = loop.RegisterFd(
            STDIN_FILENO, EPOLLIN,
            [&loop, &session, &watcher, &port, &eof_timer](std::uint32_t) {
              if (port.ExternalEditorActive() || eof_timer.Active()) return;
              std::array<char, 4096> buf{};
              const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
              if (n > 0) {
                session.SendInputBytes(
                    {buf.data(), static_cast<std::size_t>(n)});
              } else if (n == 0 || (errno != EINTR && errno != EAGAIN &&
                                    errno != EWOULDBLOCK)) {
                if (const int drained_sig = watcher.DrainPending();
                    drained_sig != 0) {
                  session.HandleTerminateSignal(drained_sig);
                } else {
                  // PTY hangup can wake stdin with EOF/EIO a moment before
                  // its SIGHUP lands in signalfd. Pause stdin interest and
                  // give signalfd one bounded window to deliver SIGHUP so
                  // terminal hangup exits 129 rather than racing into EOF/EIO.
                  const int eof_code = n == 0 ? 0 : 1;
                  (void)loop.ModifyFd(STDIN_FILENO, 0);
                  eof_timer.ScheduleAfter(
                      pike::EventLoop::Milliseconds{50},
                      [&session, &watcher, eof_code]() {
                        if (session.ExitRequested()) return;
                        if (const int pending_sig = watcher.DrainPending();
                            pending_sig != 0) {
                          session.HandleTerminateSignal(pending_sig);
                        } else {
                          session.HandleEof(eof_code);
                        }
                      });
                }
              }
            });
        !reg) {
      if (active_session) *active_session = nullptr;
      session.Stop();
      raw->Restore();
      std::fprintf(stderr, "%s\n", pike::FormatError(reg.error()).c_str());
      return 2;
    }
    port.SetDrainSignals([&watcher, on_term]() {
      if (const int s = watcher.DrainPending(); s != 0) on_term(s);
    });
    if (const auto sz = QueryTerminalSize(STDOUT_FILENO);
        sz.columns != init_sz.columns || sz.rows != init_sz.rows) {
      session.Resize(sz.columns, sz.rows);
    }
    pumped = loop.RunUntil(lifetime_op, pike::EventLoop::Now() + kLifetime);
    (void)loop.RemoveFd(STDIN_FILENO);
    pump_failed = !pumped && !session.ExitRequested();
    if (pump_failed) session.HandleEof(1);
    port.FinishEditorForExit();
    port.SetDrainSignals({});
    if (active_session) *active_session = nullptr;
    // Keep termination signals masked and queued in signalfd until all
    // terminal recovery output and termios restoration have completed.
    session.Stop();
    raw->Restore();
  }
  if (pump_failed) {
    std::fprintf(stderr, "%s\n", pike::FormatError(pumped.error()).c_str());
    return 1;
  }
  return session.ExitCode();
}

}  // namespace

int RunTui(const TuiOptions& options) {
  const ScopedTerminalSignalMask early_mask;
  if (!early_mask.blocked()) {
    std::fprintf(stderr, "failed to block terminal lifecycle signals\n");
    return 2;
  }
  auto needs_trust = std::make_shared<bool>(false);
  auto startup_check = std::make_shared<bool>(true);
  auto rt_opts = options.runtime;
  rt_opts.has_ui = true;
  rt_opts.async_mcp_startup = true;
  if (!rt_opts.trust_prompt) {
    rt_opts.trust_prompt =
        [needs_trust, startup_check](
            std::string_view,
            const std::vector<pike::config::ProjectTrustOption>&)
        -> std::optional<pike::config::ProjectTrustOption> {
      if (*startup_check) *needs_trust = true;
      return std::nullopt;
    };
  }
  auto active_session = std::make_shared<TuiSession*>(nullptr);
  auto channel = pike::frontend::SessionChannel::Open(
      std::move(rt_opts),
      [active_session](std::string_view srv, std::string_view url) {
        if (*active_session) {
          (*active_session)->ShowOAuthPrompt(srv, url);
          return;
        }
        std::fprintf(stderr,
                     "MCP server '%.*s' requires OAuth authorization; open:\n"
                     "%.*s\n",
                     static_cast<int>(srv.size()), srv.data(),
                     static_cast<int>(url.size()), url.data());
      });
  *startup_check = false;
  if (!channel) {
    std::fprintf(stderr, "%s\n", pike::FormatError(channel.error()).c_str());
    return 2;
  }
  auto ctrl_opts = options;
  if (*needs_trust) ctrl_opts.prompt_project_trust_on_startup = true;
  return RunTuiChannelLoop(**channel, ctrl_opts, active_session);
}

}  // namespace pike::tui
