#pragma once

#include <memory>
#include <utility>

#if defined(__clang__) && defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetimebound)
#define PIKE_LIFETIMEBOUND [[clang::lifetimebound]]
#endif
#endif
#ifndef PIKE_LIFETIMEBOUND
#define PIKE_LIFETIMEBOUND
#endif

namespace pike {

template <typename T>
class LifetimeOwner;

// Non-owning single-threaded handle tied to a LifetimeOwner<T>.
// Returns nullptr once the owner is destroyed or explicitly invalidated,
// eliminating raw pointer + separate shared_ptr<bool> liveness pairs.
template <typename T>
class WeakHandle {
 public:
  WeakHandle() noexcept = default;

  [[nodiscard]] T* Get() const noexcept {
    return state_ != nullptr ? *state_ : nullptr;
  }

  [[nodiscard]] bool Alive() const noexcept { return Get() != nullptr; }
  [[nodiscard]] explicit operator bool() const noexcept { return Alive(); }

 private:
  friend class LifetimeOwner<T>;

  explicit WeakHandle(std::shared_ptr<T*> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<T*> state_{};
};

// Owns the liveness anchor for a single-threaded object T.
// Automatically nulls all issued WeakHandle<T> instances on destruction
// (or earlier via Invalidate()).
template <typename T>
class LifetimeOwner {
 public:
  explicit LifetimeOwner(T* owner) : state_(std::make_shared<T*>(owner)) {}

  ~LifetimeOwner() noexcept { Invalidate(); }

  LifetimeOwner(const LifetimeOwner&) = delete;
  LifetimeOwner& operator=(const LifetimeOwner&) = delete;
  LifetimeOwner(LifetimeOwner&&) = delete;
  LifetimeOwner& operator=(LifetimeOwner&&) = delete;

  [[nodiscard]] WeakHandle<T> Weak() const noexcept {
    return WeakHandle<T>{state_};
  }

  [[nodiscard]] bool Alive() const noexcept {
    return state_ != nullptr && *state_ != nullptr;
  }

  void Invalidate() noexcept {
    if (state_ != nullptr) {
      *state_ = nullptr;
    }
  }

  // Permanently invalidates all previously issued WeakHandles and starts a new
  // liveness epoch bound to `owner`.
  void Reset(T* owner) {
    Invalidate();
    state_ = std::make_shared<T*>(owner);
  }

 private:
  std::shared_ptr<T*> state_;
};

}  // namespace pike
