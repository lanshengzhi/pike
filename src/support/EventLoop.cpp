#include "pike/support/EventLoop.hpp"

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

namespace pike {

EventLoop::EventLoop() {
  epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
  timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (epoll_fd_ >= 0 && timer_fd_ >= 0) {
    epoll_event ev{.events = EPOLLIN, .data = {.fd = timer_fd_}};
    epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &ev);
  }
}

EventLoop::~EventLoop() {
  if (timer_fd_ >= 0) {
    close(timer_fd_);
  }
  if (epoll_fd_ >= 0) {
    close(epoll_fd_);
  }
}

OpId EventLoop::CreateOp() noexcept { return next_op_id_++; }

void EventLoop::Complete(OpId op) noexcept { ops_[op] = true; }

bool EventLoop::IsComplete(OpId op) const noexcept {
  const auto it = ops_.find(op);
  return it != ops_.end() && it->second;
}

OpId EventLoop::ScheduleTimer(Deadline at, TimerCallback cb) {
  const OpId id = CreateOp();
  const std::uint64_t seq = next_seq_++;
  auto [it, inserted] = timers_.insert(TimerEntry{
      .deadline = at,
      .seq = seq,
      .id = id,
      .callback = std::move(cb),
  });
  (void)inserted;
  timer_index_.emplace(id, it);
  ArmTimerFd();
  return id;
}

bool EventLoop::CancelTimer(OpId timer) noexcept {
  const auto it = timer_index_.find(timer);
  if (it == timer_index_.end()) {
    return false;
  }
  const bool was_earliest =
      it->second == timers_.begin() && !timers_.empty();
  timers_.erase(it->second);
  timer_index_.erase(it);
  if (was_earliest) {
    ArmTimerFd();
  }
  return true;
}

Status EventLoop::RegisterFd(int fd, std::uint32_t epoll_events, FdCallback cb) {
  if (fd < 0 || epoll_events == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "EventLoop::RegisterFd requires a valid fd and non-empty "
                "event mask");
  }
  if (fds_.contains(fd)) {
    return Fail(ErrorCode::kAlreadyExists,
                "EventLoop::RegisterFd: fd already registered");
  }
  epoll_event ev{.events = epoll_events, .data = {.fd = fd}};
  if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  fds_.emplace(fd, FdEntry{.events = epoll_events, .callback = std::move(cb)});
  return Ok();
}

Status EventLoop::ModifyFd(int fd, std::uint32_t epoll_events) noexcept {
  const auto it = fds_.find(fd);
  if (it == fds_.end()) {
    return Fail(ErrorCode::kNotFound,
                "EventLoop::ModifyFd: fd not registered");
  }
  epoll_event ev{.events = epoll_events, .data = {.fd = fd}};
  if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  it->second.events = epoll_events;
  return Ok();
}

Status EventLoop::RemoveFd(int fd) noexcept {
  const auto it = fds_.find(fd);
  if (it == fds_.end()) {
    return Fail(ErrorCode::kNotFound,
                "EventLoop::RemoveFd: fd not registered");
  }
  fds_.erase(it);
  if (epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr) != 0 && errno != ENOENT) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  return Ok();
}

void EventLoop::ArmTimerFd() {
  if (timer_fd_ < 0) {
    return;
  }
  itimerspec its{};
  if (!timers_.empty()) {
    const Deadline earliest = timers_.begin()->deadline;
    const Deadline now = Now();
    if (earliest > now) {
      const auto ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(earliest - now)
              .count();
      its.it_value.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
      its.it_value.tv_nsec = static_cast<long>(ns % 1'000'000'000);
    } else {
      // {0, 0} would disarm; 1 ns fires on the next epoll_wait.
      its.it_value.tv_nsec = 1;
    }
  }
  timerfd_settime(timer_fd_, /*flags=*/0, &its, /*old_value=*/nullptr);
}

void EventLoop::DrainTimerFd() {
  std::uint64_t expirations = 0;
  while (true) {
    const ssize_t n = read(timer_fd_, &expirations, sizeof(expirations));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n != static_cast<ssize_t>(sizeof(expirations))) {
      break;
    }
  }
}

void EventLoop::FireExpiredTimers() {
  const Deadline now = Now();
  // Extract expired timers first, re-arm the timerfd, and only then invoke
  // callbacks: a callback may start a nested RunUntil pump, which must
  // observe the re-armed timerfd for the remaining deadlines.
  std::vector<TimerCallback> due;
  while (!timers_.empty() && timers_.begin()->deadline <= now) {
    auto node = timers_.extract(timers_.begin());
    timer_index_.erase(node.value().id);
    due.push_back(std::move(node.value().callback));
  }
  ArmTimerFd();
  for (TimerCallback& cb : due) {
    cb();
  }
}

int EventLoop::CeilWaitMs(Deadline at) noexcept {
  constexpr int kMaxWaitMs = 24 * 60 * 60 * 1000;
  const auto remaining = at - Now();
  if (remaining <= Clock::duration::zero()) {
    return 0;
  }
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
  const auto ms = (ns + 999'999) / 1'000'000;
  return ms > kMaxWaitMs ? kMaxWaitMs : static_cast<int>(ms);
}

int EventLoop::ComputeWaitMs(Deadline deadline) const noexcept {
  constexpr int kMaxWaitMs = 24 * 60 * 60 * 1000;
  int wait_ms = timers_.empty() ? kMaxWaitMs : CeilWaitMs(timers_.begin()->deadline);
  const int deadline_ms = CeilWaitMs(deadline);
  if (deadline_ms < wait_ms) {
    wait_ms = deadline_ms;
  }
  return wait_ms;
}

Status EventLoop::RunUntil(OpId target, Deadline deadline) {
  if (pump_depth_ >= kMaxPumpDepth) {
    return Fail(ErrorCode::kRecursionLimitExceeded,
                "EventLoop::RunUntil exceeded maximum nested pump depth")
        .WithSysOrHttpCode(static_cast<std::int64_t>(pump_depth_));
  }
  ++pump_depth_;
  const auto decrement_depth = [this]() noexcept { --pump_depth_; };

  while (!IsComplete(target)) {
    if (Now() >= deadline) {
      decrement_depth();
      return Fail(ErrorCode::kTimeout,
                  "EventLoop::RunUntil deadline expired before operation "
                  "completed");
    }
    epoll_event events[64];
    const int n = epoll_wait(epoll_fd_, events, 64, ComputeWaitMs(deadline));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int err = errno;
      decrement_depth();
      return Fail(ErrorCode::kIoError, std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    for (int i = 0; i < n; ++i) {
      const int fd = events[i].data.fd;
      if (fd == timer_fd_ && (events[i].events & EPOLLIN) != 0) {
        DrainTimerFd();
        FireExpiredTimers();
        continue;
      }
      const auto it = fds_.find(fd);
      if (it != fds_.end()) {
        it->second.callback(events[i].events);
      }
    }
  }

  decrement_depth();
  ops_.erase(target);
  return Ok();
}

}  // namespace pike
