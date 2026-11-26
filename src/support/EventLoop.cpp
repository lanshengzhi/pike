#include "pike/support/EventLoop.hpp"

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

namespace {

// Renders `events` as symbolic epoll flag names joined with '|', ordered by
// bit value; bits without a known name fall back to hex. Deterministic: the
// same mask always renders the same string.
std::string DescribeEpollEvents(std::uint32_t events) {
  struct NamedBit {
    std::uint32_t bit;
    std::string_view name;
  };
  static constexpr NamedBit kNamedBits[]{
      {EPOLLIN, "EPOLLIN"},         {EPOLLPRI, "EPOLLPRI"},
      {EPOLLOUT, "EPOLLOUT"},       {EPOLLERR, "EPOLLERR"},
      {EPOLLHUP, "EPOLLHUP"},       {EPOLLRDNORM, "EPOLLRDNORM"},
      {EPOLLRDBAND, "EPOLLRDBAND"}, {EPOLLWRNORM, "EPOLLWRNORM"},
      {EPOLLWRBAND, "EPOLLWRBAND"}, {EPOLLMSG, "EPOLLMSG"},
      {EPOLLRDHUP, "EPOLLRDHUP"},   {EPOLLEXCLUSIVE, "EPOLLEXCLUSIVE"},
      {EPOLLWAKEUP, "EPOLLWAKEUP"}, {EPOLLONESHOT, "EPOLLONESHOT"},
      {EPOLLET, "EPOLLET"},
  };

  std::string mask;
  std::uint32_t named = 0;
  for (const NamedBit& entry : kNamedBits) {
    if ((events & entry.bit) == 0) {
      continue;
    }
    if (!mask.empty()) {
      mask += '|';
    }
    mask += entry.name;
    named |= entry.bit;
  }
  if (const std::uint32_t unnamed = events & ~named; unnamed != 0) {
    if (!mask.empty()) {
      mask += '|';
    }
    mask += std::format("{:#x}", unnamed);
  }
  if (mask.empty()) {
    mask = "0x0";
  }
  return mask;
}

// Renders the distance of `at` from `now` as a whole-millisecond magnitude,
// truncated toward zero. `at <= now` counts as overdue, matching the
// FireExpiredTimers() boundary.
std::string DescribeDeadlineDistance(EventLoop::Deadline at,
                                     EventLoop::Deadline now) {
  const auto delta =
      std::chrono::duration_cast<EventLoop::Milliseconds>(at - now);
  if (at <= now) {
    return std::format("overdue by {}ms", -delta.count());
  }
  return std::format("due in {}ms", delta.count());
}

}  // namespace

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

OpId EventLoop::CreateOp() {
  const OpId id = next_op_id_++;
  pending_ops_.insert(id);
  return id;
}

void EventLoop::Complete(OpId op) noexcept {
  if (op == 0) {
    return;
  }
  pending_ops_.erase(op);
  if (pending_ops_.empty() && pending_ops_.bucket_count() > 64) {
    std::unordered_set<OpId>{}.swap(pending_ops_);
  }
  for (PumpWaiter* waiter = head_waiter_; waiter != nullptr;
       waiter = waiter->next) {
    if (waiter->target == op) {
      waiter->completed = true;
    }
  }
  completed_ring_[completed_ring_cursor_++ % kCompletedRingSize] = op;
}

bool EventLoop::IsComplete(OpId op) const noexcept {
  if (op == 0) {
    return false;
  }
  for (const PumpWaiter* waiter = head_waiter_; waiter != nullptr;
       waiter = waiter->next) {
    if (waiter->target == op && waiter->completed) {
      return true;
    }
  }
  for (const OpId entry : completed_ring_) {
    if (entry == op) {
      return true;
    }
  }
  return false;
}

bool EventLoop::ConsumeCompletedFromRing(OpId op) noexcept {
  if (op == 0) {
    return false;
  }
  bool found = false;
  for (OpId& entry : completed_ring_) {
    if (entry == op) {
      entry = 0;
      found = true;
    }
  }
  return found;
}

OpId EventLoop::ScheduleTimer(Deadline at, TimerCallback cb) {
  // Timer handles share the OpId space but live in timers_/timer_index_,
  // not the operation registry.
  const OpId id = next_op_id_++;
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
  const bool was_earliest = it->second == timers_.begin() && !timers_.empty();
  timers_.erase(it->second);
  timer_index_.erase(it);
  if (was_earliest) {
    ArmTimerFd();
  }
  return true;
}

Status EventLoop::RegisterFd(int fd, std::uint32_t epoll_events,
                             FdCallback cb) {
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
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  fds_.emplace(
      fd, FdEntry{.events = epoll_events,
                  .callback = std::make_shared<FdCallback>(std::move(cb))});
  return Ok();
}

Status EventLoop::ModifyFd(int fd, std::uint32_t epoll_events) noexcept {
  const auto it = fds_.find(fd);
  if (it == fds_.end()) {
    return Fail(ErrorCode::kNotFound, "EventLoop::ModifyFd: fd not registered");
  }
  epoll_event ev{.events = epoll_events, .data = {.fd = fd}};
  if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  it->second.events = epoll_events;
  return Ok();
}

Status EventLoop::RemoveFd(int fd) noexcept {
  const auto it = fds_.find(fd);
  if (it == fds_.end()) {
    return Fail(ErrorCode::kNotFound, "EventLoop::RemoveFd: fd not registered");
  }
  fds_.erase(it);
  if (epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr) != 0 &&
      errno != ENOENT) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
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
  // Leave all but the current timer in the queue so callbacks can cancel
  // them and nested pumps can dispatch them, even if already overdue.
  while (!timers_.empty() && timers_.begin()->deadline <= Now()) {
    auto node = timers_.extract(timers_.begin());
    timer_index_.erase(node.value().id);
    ArmTimerFd();
    node.value().callback();
  }
  ArmTimerFd();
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
  int wait_ms =
      timers_.empty() ? kMaxWaitMs : CeilWaitMs(timers_.begin()->deadline);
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
  if (ConsumeCompletedFromRing(target)) {
    return Ok();
  }

  // RAII guard for one nested pump. The waiter node itself lives in the
  // loop's waiter_stack_ slot for this depth (not in this guard): storing
  // the address of a local into the longer-lived head_waiter_ is flagged
  // by GCC's -Wdangling-pointer under -O2/-O3 inlining. Slots are reused
  // across pumps at the same depth, so the node is fully re-initialized
  // on entry.
  struct ScopedPump {
    EventLoop& loop;
    PumpWaiter& waiter;

    ScopedPump(EventLoop& loop_ref, OpId target_op) noexcept
        : loop(loop_ref), waiter(loop_ref.waiter_stack_[loop_ref.pump_depth_]) {
      waiter = PumpWaiter{.target = target_op,
                          .completed = loop_ref.IsComplete(target_op),
                          .next = loop_ref.head_waiter_};
      ++loop.pump_depth_;
      loop.head_waiter_ = &waiter;
    }

    ~ScopedPump() {
      PumpWaiter** cur = &loop.head_waiter_;
      while (*cur != nullptr) {
        if (*cur == &waiter) {
          *cur = waiter.next;
          break;
        }
        cur = &(*cur)->next;
      }
      --loop.pump_depth_;
    }

    ScopedPump(const ScopedPump&) = delete;
    ScopedPump& operator=(const ScopedPump&) = delete;
    ScopedPump(ScopedPump&&) = delete;
    ScopedPump& operator=(ScopedPump&&) = delete;
  };

  ScopedPump pump{*this, target};

  while (!pump.waiter.completed) {
    if (Now() >= deadline) {
      return Fail(ErrorCode::kTimeout,
                  std::format("EventLoop::RunUntil deadline expired before "
                              "operation completed\n{}",
                              DescribePending()));
    }
    epoll_event events[64];
    const int n = epoll_wait(epoll_fd_, events, 64, ComputeWaitMs(deadline));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int err = errno;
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
        // A callback may remove its own registration while it is running.
        auto callback = it->second.callback;
        (*callback)(events[i].events);
      }
    }
  }

  (void)ConsumeCompletedFromRing(target);
  return Ok();
}

std::string EventLoop::DescribePending() const {
  std::vector<OpId> pending_ops(pending_ops_.begin(), pending_ops_.end());
  std::sort(pending_ops.begin(), pending_ops.end());

  std::vector<std::pair<int, std::uint32_t>> watched;
  for (const auto& [fd, entry] : fds_) {
    watched.emplace_back(fd, entry.events);
  }
  std::sort(watched.begin(), watched.end());

  const Deadline now = Now();
  std::size_t overdue = 0;
  for (const TimerEntry& timer : timers_) {
    if (timer.deadline <= now) {
      ++overdue;
    }
  }

  std::string out = std::format(
      "EventLoop pending state: {} pending ops, {} timers, {} watched fds",
      pending_ops.size(), timers_.size(), watched.size());

  out += std::format("\npending ops ({})", pending_ops.size());
  if (!pending_ops.empty()) {
    out += ':';
  }
  for (const OpId op : pending_ops) {
    out += std::format(" {}", op);
  }

  out += std::format("\ntimers ({})", timers_.size());
  if (!timers_.empty()) {
    out += ": next deadline ";
    out += DescribeDeadlineDistance(timers_.begin()->deadline, now);
    if (overdue > 0) {
      out += std::format(" ({} overdue)", overdue);
    }
    // timers_ is ordered by (deadline, seq): equal deadlines list in
    // schedule order.
    for (const TimerEntry& timer : timers_) {
      out += std::format("\n  timer {}: ", timer.id);
      out += DescribeDeadlineDistance(timer.deadline, now);
    }
  }

  out += std::format("\nwatched fds ({})", watched.size());
  for (const auto& [fd, events] : watched) {
    out += std::format("\n  fd {}: ", fd);
    out += DescribeEpollEvents(events);
  }

  return out;
}

}  // namespace pike
