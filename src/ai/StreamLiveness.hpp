#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/SseParser.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pike::ai::detail {

// Lets a protocol decoder report provisional successful terminal evidence
// (with an optional protocol-specific reason token for consistency checks)
// without owning or extending the lifetime of the liveness monitor. An absent
// reason token means terminal evidence with no comparable reason.
struct TerminalSignal {
  std::function<void(std::optional<std::string_view>)> cb{};

  void Emit(std::optional<std::string_view> key) const {
    if (cb) {
      auto local = cb;
      local(key);
    }
  }
};

// Enforces the AI valid-activity idle and semantic tail timers for one model
// inference stream (L4 Q195–Q197). HTTP connection and total transfer timeouts
// belong to HttpClient and caller operation deadlines belong to callers, so
// activity here only re-arms the idle timer (ArmIdle) and never extends a
// transfer.
//
// Eligible activity (Q196) is delivered via OnOriginHeaders (valid origin
// headers), OnSseComment (complete SSE comment lines), and OnDecodedEvent
// (decoder-accepted `ping` heartbeats and non-empty decoder-accepted SSE data
// events). Partial bytes, incomplete lines, interim 1xx headers and rejected
// or malformed events never reach ArmIdle.
//
// Semantic tail (Q197): starts once at OnTerminal() with the first provisional
// successful terminal and is nonrenewable. Conflicting terminal tokens reported
// afterwards invoke on_conflict at most once. The owner decides when HTTP body
// completion settles the stream and calls Stop() before completing callbacks.
class StreamLiveness {
 public:
  static constexpr std::chrono::milliseconds kDefaultIdleTimeout{120'000};
  static constexpr std::chrono::milliseconds kDefaultTailTimeout{5'000};

  struct Config {
    std::chrono::milliseconds idle_timeout{kDefaultIdleTimeout};
    std::chrono::milliseconds tail_timeout{kDefaultTailTimeout};
    pike::TimerHooks timer_hooks{};
  };

  StreamLiveness(pike::EventLoop& loop, Config cfg);
  ~StreamLiveness() noexcept;

  StreamLiveness(const StreamLiveness&) = delete;
  StreamLiveness& operator=(const StreamLiveness&) = delete;
  StreamLiveness(StreamLiveness&&) = delete;
  StreamLiveness& operator=(StreamLiveness&&) = delete;

  void SetOnTimeout(
      std::move_only_function<void(pike::Error timeout_error)> cb) {
    on_timeout_ = std::move(cb);
  }
  void SetOnConflict(std::move_only_function<void()> cb) {
    on_conflict_ = std::move(cb);
  }

  void Start();
  void Stop() noexcept;

  void OnOriginHeaders();
  void OnSseComment();
  void OnDecodedEvent(const pike::SseParser::Event& ev);
  void OnTerminal(std::optional<std::string_view> terminal_key);

 private:
  void ArmIdle();
  void OnIdleTimer();
  void OnTailTimer();
  void HandleTimeout(pike::Error timeout_error);

  pike::EventLoop& loop_;
  std::chrono::milliseconds idle_timeout_;
  std::chrono::milliseconds tail_timeout_;
  pike::TimerHooks timer_hooks_{};
  pike::LifetimeOwner<StreamLiveness> lifetime_{this};
  std::move_only_function<void(pike::Error)> on_timeout_{};
  std::move_only_function<void()> on_conflict_{};
  std::optional<std::string> terminal_key_{};
  bool started_{false};
  bool tail_started_{false};
  bool conflict_reported_{false};
  bool timed_out_{false};
  bool stopped_{false};
  // Handles last: destroyed before the lifetime token and callbacks above.
  pike::ScopedTimer idle_timer_{};
  pike::ScopedTimer tail_timer_{};
};

}  // namespace pike::ai::detail
