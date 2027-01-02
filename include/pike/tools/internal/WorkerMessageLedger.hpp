#pragma once

#include <cstdint>

namespace pike::tools::codemode {

// Tool calls and discovery share a sequence. Replies may arrive in any order.
class WorkerMessageLedger {
 public:
  [[nodiscard]] bool AcceptRequest(std::uint64_t id) noexcept {
    if (state_ != State::kRunning || id <= last_id_ ||
        (last_id_ == 0U && id != 1U)) {
      Fail();
      return false;
    }
    last_id_ = id;
    return true;
  }

  [[nodiscard]] bool Complete() noexcept {
    if (state_ != State::kRunning) {
      Fail();
      return false;
    }
    state_ = State::kCompleted;
    return true;
  }

  void Fail() noexcept { state_ = State::kFailed; }
  [[nodiscard]] bool Completed() const noexcept {
    return state_ == State::kCompleted;
  }
  [[nodiscard]] bool Failed() const noexcept {
    return state_ == State::kFailed;
  }

 private:
  enum class State : std::uint8_t { kRunning, kCompleted, kFailed };
  std::uint64_t last_id_{0};
  State state_{State::kRunning};
};

}  // namespace pike::tools::codemode
