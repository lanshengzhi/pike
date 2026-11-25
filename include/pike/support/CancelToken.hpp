#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace pike {

namespace detail {

struct CancelCallbackEntry {
  std::uint64_t id{0};
  std::move_only_function<void()> callback{};
};

struct CancelState {
  std::atomic<bool> cancelled{false};
  std::uint64_t next_id{1};
  std::vector<CancelCallbackEntry> callbacks{};
};

}  // namespace detail

class CancelSource;

// Lightweight, copyable view of a structured cancellation signal (ADR-0001).
//
// `IsCancelled()` uses an acquire atomic load and may be polled safely from
// `OffloadPool` background closures. `OnCancel()` and `Registration` teardown
// must run on the owning `EventLoop` thread.
class CancelToken {
 public:
  // RAII handle for one registered `OnCancel` callback. Unregisters
  // automatically on destruction or `Reset()`.
  class Registration {
   public:
    Registration() noexcept = default;
    ~Registration();

    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&& other) noexcept;
    Registration& operator=(Registration&& other) noexcept;

    [[nodiscard]] explicit operator bool() const noexcept {
      return state_ != nullptr && id_ != 0;
    }

    void Reset() noexcept;

   private:
    friend class CancelToken;
    Registration(std::shared_ptr<detail::CancelState> state,
                 std::uint64_t id) noexcept;

    std::shared_ptr<detail::CancelState> state_{};
    std::uint64_t id_{0};
  };

  // Default-constructed token can never be cancelled and performs zero
  // allocations.
  CancelToken() noexcept = default;

  [[nodiscard]] bool CanBeCancelled() const noexcept {
    return state_ != nullptr;
  }

  [[nodiscard]] bool IsCancelled() const noexcept {
    return state_ != nullptr &&
           state_->cancelled.load(std::memory_order_acquire);
  }

  // Registers `callback` to fire when cancellation is requested. If this token
  // is already cancelled, invokes `callback` synchronously and returns an empty
  // `Registration`.
  [[nodiscard]] Registration OnCancel(
      std::move_only_function<void()> callback) const;

 private:
  friend class CancelSource;
  explicit CancelToken(std::shared_ptr<detail::CancelState> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<detail::CancelState> state_{};
};

// Owner of one structured cancellation scope on the `EventLoop` thread.
class CancelSource {
 public:
  CancelSource();
  ~CancelSource() = default;

  CancelSource(const CancelSource&) = delete;
  CancelSource& operator=(const CancelSource&) = delete;
  CancelSource(CancelSource&&) noexcept = default;
  CancelSource& operator=(CancelSource&&) noexcept = default;

  [[nodiscard]] CancelToken Token() const noexcept {
    return CancelToken{state_};
  }

  [[nodiscard]] bool IsCancelled() const noexcept {
    return state_ != nullptr &&
           state_->cancelled.load(std::memory_order_acquire);
  }

  // Signals cancellation idempotently and invokes all registered callbacks in
  // registration order on the current (`EventLoop`) thread.
  void Cancel();

 private:
  std::shared_ptr<detail::CancelState> state_{};
};

}  // namespace pike
