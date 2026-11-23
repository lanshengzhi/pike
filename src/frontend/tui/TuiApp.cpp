#include "pike/tui/TuiApp.hpp"

#include "DifferentialRenderer.hpp"
#include "KeepAwake.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalHost.hpp"
#include "TerminalSession.hpp"
#include "TuiController.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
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

std::optional<pike::config::ProjectTrustOption> PromptProjectTrustOnTty(
    std::string_view cwd,
    const std::vector<pike::config::ProjectTrustOption>& options) {
  if (options.empty()) {
    return std::nullopt;
  }
  std::fprintf(
      stderr,
      "Project %.*s contains project-local configuration or resources.\n"
      "Trust this project?\n",
      static_cast<int>(cwd.size()), cwd.data());
  for (std::size_t i = 0; i < options.size(); ++i) {
    std::fprintf(stderr, "  %zu) %s\n", i + 1, options[i].label.c_str());
  }
  std::fprintf(stderr, "Select [1-%zu] (Ctrl+D to decline): ", options.size());
  std::fflush(stderr);

  char line[64];
  if (std::fgets(line, sizeof(line), stdin) == nullptr) {
    std::fprintf(stderr, "\n");
    return std::nullopt;
  }
  const std::string trimmed = detail::TrimAscii(line);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  char* end = nullptr;
  const unsigned long choice = std::strtoul(trimmed.c_str(), &end, 10);
  if (end == trimmed.c_str() || *end != '\0' || choice < 1 ||
      choice > options.size()) {
    return std::nullopt;
  }
  return options[static_cast<std::size_t>(choice - 1)];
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

// SIGWINCH via signalfd keeps resize handling on the single-threaded epoll
// EventLoop (ADR-0001).
class ResizeWatcher {
 public:
  ResizeWatcher(pike::EventLoop& loop,
                std::move_only_function<void()> on_resize)
      : loop_(loop) {
    sigemptyset(&mask_);
    sigaddset(&mask_, SIGWINCH);
    if (::sigprocmask(SIG_BLOCK, &mask_, &previous_) != 0) {
      return;
    }
    blocked_ = true;
    fd_ = ::signalfd(-1, &mask_, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd_ < 0) {
      return;
    }
    const pike::Status registered = loop.RegisterFd(
        fd_, EPOLLIN,
        [fd = fd_, callback = std::move(on_resize)](std::uint32_t) mutable {
          signalfd_siginfo info{};
          while (::read(fd, &info, sizeof(info)) ==
                 static_cast<ssize_t>(sizeof(info))) {
          }
          callback();
        });
    if (!registered.has_value()) {
      (void)::close(fd_);
      fd_ = -1;
    }
  }

  ~ResizeWatcher() {
    if (fd_ >= 0) {
      (void)loop_.RemoveFd(fd_);
      (void)::close(fd_);
      fd_ = -1;
    }
    if (blocked_) {
      (void)::sigprocmask(SIG_SETMASK, &previous_, nullptr);
    }
  }

  ResizeWatcher(const ResizeWatcher&) = delete;
  ResizeWatcher& operator=(const ResizeWatcher&) = delete;
  ResizeWatcher(ResizeWatcher&&) = delete;
  ResizeWatcher& operator=(ResizeWatcher&&) = delete;

 private:
  pike::EventLoop& loop_;
  int fd_{-1};
  bool blocked_{false};
  sigset_t mask_{};
  sigset_t previous_{};
};

// Concrete POSIX TTY adapter implementing TerminalHost for RunTui.
class PosixTerminalHost final : public detail::TerminalHost {
 public:
  PosixTerminalHost(pike::EventLoop& loop, RawTerminal& raw_terminal,
                    DifferentialRenderer& renderer, pike::OpId lifetime_op)
      : loop_(loop),
        raw_terminal_(raw_terminal),
        renderer_(renderer),
        keep_awake_(loop, MakeKeepAwakeConfig()),
        lifetime_op_(lifetime_op) {}

  pike::Status CopyToClipboard(std::string_view text,
                               const TerminalCapabilities& caps) override {
    return pike::tui::CopyToClipboard(text, caps, STDOUT_FILENO);
  }

  pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) override {
    const std::vector<std::string> parts = SplitShellArgs(editor_cmd);
    if (parts.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid external editor command");
    }

    char dir_tmpl[] = "/tmp/pike-editor-XXXXXX";
    if (::mkdtemp(dir_tmpl) == nullptr) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create temp dir for external editor");
    }
    const std::string tmp_dir{dir_tmpl};
    const std::string tmp_file = tmp_dir + "/prompt.md";
    {
      std::FILE* f = std::fopen(tmp_file.c_str(), "wb");
      if (f == nullptr) {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        return pike::Fail(pike::ErrorCode::kIoError,
                          "failed to create temp file for external editor");
      }
      [[maybe_unused]] const std::size_t written =
          std::fwrite(initial_text.data(), 1, initial_text.size(), f);
      std::fclose(f);
    }

    renderer_.Suspend();
    raw_terminal_.Suspend();

    const pid_t pid = ::fork();
    int exit_status = -1;
    if (pid == 0) {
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

    (void)raw_terminal_.Resume();
    renderer_.Resume();

    std::string updated;
    bool loaded = false;
    if (exit_status == 0) {
      if (std::FILE* f = std::fopen(tmp_file.c_str(), "rb"); f != nullptr) {
        char buf[4096];
        while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
          updated.append(buf, n);
          if (n < sizeof(buf)) break;
        }
        std::fclose(f);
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
      renderer_.WriteRaw(notify);
    }
  }

  void RequestExit(int /*code*/) override {
    keep_awake_.Release();
    if (lifetime_op_ != 0) {
      loop_.Complete(lifetime_op_);
    }
  }

 private:
  static KeepAwakeConfig MakeKeepAwakeConfig() {
    KeepAwakeConfig cfg;
    cfg.is_tty = (::isatty(STDOUT_FILENO) == 1);
    return cfg;
  }

  pike::EventLoop& loop_;
  RawTerminal& raw_terminal_;
  DifferentialRenderer& renderer_;
  KeepAwake keep_awake_;
  pike::OpId lifetime_op_{0};
};

}  // namespace

int RunTui(const TuiOptions& options) {
  auto startup_prompt_allowed = std::make_shared<bool>(true);
  pike::frontend::FrontendRuntime::Options runtime_options = options.runtime;
  runtime_options.resources.has_ui = true;
  runtime_options.async_mcp_startup = true;
  if (!runtime_options.resources.trust_prompt) {
    runtime_options.resources.trust_prompt =
        [startup_prompt_allowed](
            std::string_view cwd,
            const std::vector<pike::config::ProjectTrustOption>& choices)
        -> std::optional<pike::config::ProjectTrustOption> {
      if (!*startup_prompt_allowed) {
        return std::nullopt;
      }
      return PromptProjectTrustOnTty(cwd, choices);
    };
  }
  auto active_controller = std::make_shared<detail::TuiController*>(nullptr);
  auto runtime = pike::frontend::FrontendRuntime::Open(
      std::move(runtime_options),
      [active_controller](std::string_view server_name, std::string_view url) {
        if (*active_controller != nullptr) {
          (*active_controller)->ShowOAuthPrompt(server_name, url);
          return;
        }
        std::fprintf(stderr,
                     "MCP server '%.*s' requires OAuth authorization; open:\n"
                     "%.*s\n",
                     static_cast<int>(server_name.size()), server_name.data(),
                     static_cast<int>(url.size()), url.data());
      });
  *startup_prompt_allowed = false;
  if (!runtime.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(runtime.error()).c_str());
    return 2;
  }

  auto raw = RawTerminal::Enable();
  if (!raw.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(raw.error()).c_str());
    return 2;
  }

  DifferentialRenderer renderer{STDOUT_FILENO, TuiMode::kFullscreen};
  renderer.SetSize(TerminalColumns(STDOUT_FILENO), TerminalRows(STDOUT_FILENO));

  pike::EventLoop& loop = (*runtime)->Loop();
  const pike::OpId lifetime_op = loop.CreateOp();
  PosixTerminalHost host{loop, *raw, renderer, lifetime_op};
  detail::TuiController controller{**runtime, renderer, host, options};
  controller.Start();
  *active_controller = &controller;

  const pike::Status registered = loop.RegisterFd(
      STDIN_FILENO, EPOLLIN, [&controller](std::uint32_t /*events*/) {
        char buffer[4096];
        const ssize_t bytes = ::read(STDIN_FILENO, buffer, sizeof(buffer));
        if (bytes > 0) {
          controller.HandleInputBytes(
              std::string_view(buffer, static_cast<std::size_t>(bytes)));
        } else if (bytes == 0) {
          controller.HandleEof(0);
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
          controller.HandleEof(1);
        }
      });
  if (!registered.has_value()) {
    *active_controller = nullptr;
    controller.Stop();
    std::fprintf(stderr, "%s\n", pike::FormatError(registered.error()).c_str());
    return 2;
  }

  ResizeWatcher resize_watcher{loop, [&controller]() {
                                 controller.HandleResize(
                                     TerminalColumns(STDOUT_FILENO),
                                     TerminalRows(STDOUT_FILENO));
                               }};
  const pike::Status pumped =
      loop.RunUntil(lifetime_op, pike::EventLoop::Now() + kLifetime);
  (void)loop.RemoveFd(STDIN_FILENO);
  *active_controller = nullptr;
  controller.Stop();
  if (!pumped.has_value() && !controller.ExitRequested()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(pumped.error()).c_str());
    return 1;
  }
  return controller.ExitCode();
}

}  // namespace pike::tui
