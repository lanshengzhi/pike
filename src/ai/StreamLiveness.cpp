#include "StreamLiveness.hpp"

#include <utility>

namespace pike::ai::detail {

StreamLiveness::StreamLiveness(pike::EventLoop& loop, Config cfg)
    : loop_(loop),
      idle_timeout_(cfg.idle_timeout.count() > 0 ? cfg.idle_timeout
                                                 : kDefaultIdleTimeout),
      tail_timeout_(cfg.tail_timeout.count() > 0 ? cfg.tail_timeout
                                                 : kDefaultTailTimeout),
      timer_hooks_(std::move(cfg.timer_hooks)) {}

StreamLiveness::~StreamLiveness() noexcept { Stop(); }

void StreamLiveness::Start() {
  if (started_) return;
  started_ = true;
  ArmIdle();
}

void StreamLiveness::Stop() noexcept {
  stopped_ = true;
  idle_timer_.Cancel();
  tail_timer_.Cancel();
  lifetime_.Invalidate();
}

void StreamLiveness::OnOriginHeaders() { ArmIdle(); }

void StreamLiveness::OnSseComment() { ArmIdle(); }

void StreamLiveness::OnDecodedEvent(const pike::SseParser::Event& ev) {
  // Non-empty payloads already accepted by the protocol decoder count, plus
  // `ping` heartbeat events even when their data payload is empty.
  if (!ev.data.empty() || ev.name == "ping") {
    ArmIdle();
  }
}

void StreamLiveness::OnTerminal(std::optional<std::string_view> terminal_key) {
  if (stopped_ || timed_out_) return;
  if (tail_started_) {
    if (terminal_key.has_value() && !terminal_key->empty()) {
      if (!terminal_key_.has_value()) {
        terminal_key_ = std::string{*terminal_key};
      } else if (*terminal_key_ != *terminal_key && !conflict_reported_) {
        conflict_reported_ = true;
        auto cb = std::move(on_conflict_);
        if (cb) cb();
      }
    }
    return;
  }
  tail_started_ = true;
  if (terminal_key.has_value()) terminal_key_ = std::string{*terminal_key};
  const auto weak = lifetime_.Weak();
  tail_timer_.Schedule(
      loop_, tail_timeout_,
      [weak]() {
        if (auto* self = weak.Get()) self->OnTailTimer();
      },
      timer_hooks_);
}

void StreamLiveness::ArmIdle() {
  if (!started_ || stopped_ || timed_out_) return;
  const auto weak = lifetime_.Weak();
  idle_timer_.Schedule(
      loop_, idle_timeout_,
      [weak]() {
        if (auto* self = weak.Get()) self->OnIdleTimer();
      },
      timer_hooks_);
}

void StreamLiveness::OnIdleTimer() {
  HandleTimeout(pike::MakeError(pike::ErrorCode::kTimeout,
                                "HTTP stream idle timeout exceeded"));
}

void StreamLiveness::OnTailTimer() {
  HandleTimeout(pike::MakeError(pike::ErrorCode::kTimeout,
                                "HTTP stream semantic tail timeout exceeded"));
}

void StreamLiveness::HandleTimeout(pike::Error timeout_error) {
  if (stopped_ || timed_out_) return;
  timed_out_ = true;
  idle_timer_.Cancel();
  tail_timer_.Cancel();
  auto cb = std::move(on_timeout_);
  if (cb) {
    cb(std::move(timeout_error));
  }
}

}  // namespace pike::ai::detail
