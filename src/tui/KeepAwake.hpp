#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

namespace pike::tui {

// Reactor-native, turn-scoped Linux idle inhibitor backed by `systemd-inhibit`
// and `pike::ProcDriver`. Acquiring holds an idle block lock for the duration
// of an active turn; releasing or destroying cancels the subprocess cleanly
// without blocking the single-threaded EventLoop.
class KeepAwake {
 public:
  explicit KeepAwake(pike::EventLoop& loop);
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

 private:
  void SpawnInhibitor(bool use_no_ask_password);
  void OnChildExit(pike::OpId op, const pike::ProcDriver::Outcome& outcome);

  pike::ProcDriver procs_;
  pike::OpId active_op_{0};
  bool held_{false};
  bool spawned_with_no_ask_password_{false};
  bool no_ask_password_unsupported_{false};
};

}  // namespace pike::tui
