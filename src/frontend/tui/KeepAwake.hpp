#pragma once

#include "TerminalCapabilities.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct KeepAwakeConfig {
  // When unset, queries `::isatty(STDOUT_FILENO) == 1`.
  std::optional<bool> is_tty{};
  // Defaults to `std::getenv` when empty.
  EnvLookup env_lookup{};
  // Absolute paths searched in order for the inhibitor and sleep executables.
  std::vector<std::string> inhibit_candidates{
      "/usr/bin/systemd-inhibit",
      "/bin/systemd-inhibit",
  };
  std::vector<std::string> sleep_candidates{
      "/usr/bin/sleep",
      "/bin/sleep",
  };
  // Optional test hook to customize argv given resolved (inhibit_path,
  // sleep_path, use_no_ask_password).
  std::function<std::vector<std::string>(std::string_view inhibit_path,
                                         std::string_view sleep_path,
                                         bool use_no_ask_password)>
      argv_builder{};
};

// Reactor-native, turn-scoped Linux idle inhibitor backed by `systemd-inhibit`
// and `pike::ProcDriver`. Acquiring holds an idle block lock for the duration
// of an active turn; releasing or destroying cancels the subprocess cleanly
// without blocking the single-threaded EventLoop.
class KeepAwake {
 public:
  explicit KeepAwake(pike::EventLoop& loop, KeepAwakeConfig config = {});
  ~KeepAwake() noexcept;

  KeepAwake(const KeepAwake&) = delete;
  KeepAwake& operator=(const KeepAwake&) = delete;
  KeepAwake(KeepAwake&&) = delete;
  KeepAwake& operator=(KeepAwake&&) = delete;

  // Returns true when keep-awake is enabled (interactive TTY and
  // PIKE_KEEP_AWAKE is not 0/false/off).
  [[nodiscard]] bool IsEnabled() const;

  // Idempotently acquires a turn-scoped idle inhibitor.
  void Acquire();

  // Idempotently releases any active idle inhibitor.
  void Release() noexcept;

  [[nodiscard]] bool held() const noexcept { return held_; }
  [[nodiscard]] bool active() const noexcept { return active_op_ != 0; }
  [[nodiscard]] pike::OpId active_op() const noexcept { return active_op_; }
  [[nodiscard]] bool fallback_used() const noexcept {
    return no_ask_password_unsupported_;
  }
  [[nodiscard]] std::size_t spawn_count() const noexcept {
    return spawn_count_;
  }

 private:
  void SpawnInhibitor(bool use_no_ask_password);
  void OnChildExit(pike::OpId op, const pike::ProcDriver::Outcome& outcome);

  pike::ProcDriver procs_;
  KeepAwakeConfig config_;
  pike::OpId active_op_{0};
  std::size_t spawn_count_{0};
  bool held_{false};
  bool spawned_with_no_ask_password_{false};
  bool no_ask_password_unsupported_{false};
};

}  // namespace pike::tui
