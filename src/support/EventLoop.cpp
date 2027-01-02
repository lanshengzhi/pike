#include "pike/support/EventLoop.hpp"

#include "pike/support/ProcDriver.hpp"

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include "pike/support/StrFormat.hpp"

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
  static constexpr auto kNamedBits = std::to_array<NamedBit>({
      {EPOLLIN, "EPOLLIN"},
      {EPOLLPRI, "EPOLLPRI"},
      {EPOLLOUT, "EPOLLOUT"},
      {EPOLLERR, "EPOLLERR"},
      {EPOLLHUP, "EPOLLHUP"},
      {EPOLLRDNORM, "EPOLLRDNORM"},
      {EPOLLRDBAND, "EPOLLRDBAND"},
      {EPOLLWRNORM, "EPOLLWRNORM"},
      {EPOLLWRBAND, "EPOLLWRBAND"},
      {EPOLLMSG, "EPOLLMSG"},
      {EPOLLRDHUP, "EPOLLRDHUP"},
      {EPOLLEXCLUSIVE, "EPOLLEXCLUSIVE"},
      {EPOLLWAKEUP, "EPOLLWAKEUP"},
      {EPOLLONESHOT, "EPOLLONESHOT"},
      {EPOLLET, "EPOLLET"},
  });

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
    mask += FormatHexPrefix(unnamed);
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
    return StrCat({"overdue by ", std::to_string(-delta.count()), "ms"});
  }
  return StrCat({"due in ", std::to_string(delta.count()), "ms"});
}

}  // namespace

EventLoop::EventLoop()
    : epoll_fd_(epoll_create1(EPOLL_CLOEXEC)),
      timer_fd_(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) {
  if (epoll_fd_.Valid() && timer_fd_.Valid()) {
    epoll_event ev{.events = EPOLLIN, .data = {.fd = timer_fd_.Get()}};
    epoll_ctl(epoll_fd_.Get(), EPOLL_CTL_ADD, timer_fd_.Get(), &ev);
  }
}

EventLoop::~EventLoop() {
  if (closing_drivers_.empty()) return;
  // Other callback owners may already have been destroyed. Keep only the
  // current watches of the detached children and their subsequent work.
  std::unordered_set<int> cleanup_fds;
  std::unordered_set<OpId> cleanup_timers;
  for (const auto& [op, driver] : closing_drivers_) {
    driver->CollectCleanupWatches(op, cleanup_fds, cleanup_timers);
  }
  std::vector<int> stale_fds;
  for (const auto& [fd, entry] : fds_) {
    if (!cleanup_fds.contains(fd)) stale_fds.push_back(fd);
  }
  for (const int fd : stale_fds) (void)RemoveFd(fd);
  std::vector<OpId> stale_timers;
  for (const auto& timer : timers_) {
    if (!cleanup_timers.contains(timer.id)) stale_timers.push_back(timer.id);
  }
  for (const OpId id : stale_timers) (void)CancelTimer(id);

  BeginCleanup();
  const auto deadline = CleanupDeadline();
  while (!closing_drivers_.empty()) {
    if (!RunUntil(closing_drivers_.begin()->first, deadline)) break;
  }
}

EventLoop::CallFrame::CallFrame(EventLoop& loop) noexcept : loop_(loop) {
  ++loop_.frame_depth_;
}

EventLoop::CallFrame::~CallFrame() {
  if (--loop_.frame_depth_ == 0) {
    loop_.RunParkedReleases();
  }
}

void EventLoop::ReleaseAfterFrames(std::move_only_function<void()> release) {
  if (!release) {
    return;
  }
  if (frame_depth_ == 0) {
    release();
    return;
  }
  parked_releases_.push_back(std::move(release));
}

void EventLoop::RunParkedReleases() noexcept {
  // A release can destroy objects that release more; drain in rounds.
  while (!parked_releases_.empty()) {
    auto batch = std::move(parked_releases_);
    parked_releases_.clear();
    for (auto& release : batch) {
      release();
    }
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
  const auto closing = closing_drivers_.extract(op);
  pending_ops_.erase(op);
  if (pending_ops_.empty() && pending_ops_.bucket_count() > 64) {
    std::unordered_set<OpId>{}.swap(pending_ops_);
  }
  if (pumping_ && active_target_ == op) {
    active_target_completed_ = true;
  }
  completed_ring_[completed_ring_cursor_++ % kCompletedRingSize] = op;
}

bool EventLoop::IsComplete(OpId op) const noexcept {
  if (op == 0) {
    return false;
  }
  if (pumping_ && active_target_ == op && active_target_completed_) {
    return true;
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
  if (epoll_ctl(epoll_fd_.Get(), EPOLL_CTL_ADD, fd, &ev) != 0) {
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
  if (epoll_ctl(epoll_fd_.Get(), EPOLL_CTL_MOD, fd, &ev) != 0) {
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
  if (epoll_ctl(epoll_fd_.Get(), EPOLL_CTL_DEL, fd, nullptr) != 0 &&
      errno != ENOENT) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  return Ok();
}

void EventLoop::ArmTimerFd() {
  if (!timer_fd_) {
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
  timerfd_settime(timer_fd_.Get(), /*flags=*/0, &its, /*old_value=*/nullptr);
}

void EventLoop::DrainTimerFd() {
  std::uint64_t expirations = 0;
  while (true) {
    const ssize_t n = read(timer_fd_.Get(), &expirations, sizeof(expirations));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n != static_cast<ssize_t>(sizeof(expirations))) {
      break;
    }
  }
}

void EventLoop::FireExpiredTimers() {
  // Leave all but the current timer in the queue so callbacks can inspect or
  // cancel subsequent timers even when they are already overdue.
  while (!timers_.empty() && timers_.begin()->deadline <= Now() &&
         Now() < CleanupDeadline()) {
    auto node = timers_.extract(timers_.begin());
    timer_index_.erase(node.value().id);
    ArmTimerFd();
    const CallFrame frame{*this};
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

void EventLoop::TrackCleanup() {
  if (cleanup_pending_++ == 0) cleanup_op_ = CreateOp();
}

void EventLoop::FinishCleanup() noexcept {
  if (--cleanup_pending_ == 0) Complete(std::exchange(cleanup_op_, 0));
}

bool EventLoop::WriteCleanupOutput(int fd, std::string_view text) noexcept {
  const int flags = ::fcntl(fd, F_GETFL);
  if (flags < 0) return false;
  const bool change = (flags & O_NONBLOCK) == 0;
  if (change && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
  while (!text.empty()) {
    const ssize_t n = ::write(fd, text.data(), text.size());
    if (n <= 0) break;
    text.remove_prefix(static_cast<std::size_t>(n));
  }
  if (change && ::fcntl(fd, F_SETFL, flags) != 0) return false;
  return text.empty();
}

void EventLoop::BeginCleanup() noexcept {
  if (!IsCleaningUp()) {
    cleanup_deadline_.store(DeadlineAfter(kCleanupTimeout),
                            std::memory_order_release);
  }
}

Status EventLoop::RunUntil(OpId target, Deadline deadline) {
  if (pumping_) {
    return Fail(
        ErrorCode::kRecursionLimitExceeded,
        "EventLoop::RunUntil is non-reentrant: cannot call RunUntil while "
        "another RunUntil pump is active (compose async work with "
        "co_await or callbacks instead)");
  }
  if (ConsumeCompletedFromRing(target)) {
    return Ok();
  }

  struct ScopedPump {
    EventLoop& loop;

    ScopedPump(EventLoop& loop_ref, OpId target_op) noexcept : loop(loop_ref) {
      loop.pumping_ = true;
      loop.active_target_ = target_op;
      loop.active_target_completed_ = loop.IsComplete(target_op);
    }

    ~ScopedPump() {
      loop.pumping_ = false;
      loop.active_target_ = 0;
      loop.active_target_completed_ = false;
    }

    ScopedPump(const ScopedPump&) = delete;
    ScopedPump& operator=(const ScopedPump&) = delete;
    ScopedPump(ScopedPump&&) = delete;
    ScopedPump& operator=(ScopedPump&&) = delete;
  };

  ScopedPump pump{*this, target};

  while (!active_target_completed_) {
    deadline = std::min(deadline, CleanupDeadline());
    if (Now() >= deadline) {
      return Fail(
          ErrorCode::kTimeout,
          StrCat({"EventLoop::RunUntil deadline expired before operation "
                  "completed\n",
                  DescribePending()}));
    }
    std::array<epoll_event, 64> events{};
    const int n =
        epoll_wait(epoll_fd_.Get(), events.data(),
                   static_cast<int>(events.size()), ComputeWaitMs(deadline));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int err = errno;
      return Fail(ErrorCode::kIoError, std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    for (int i = 0; i < n && Now() < CleanupDeadline(); ++i) {
      const auto idx = static_cast<std::size_t>(i);
      const int fd = events[idx].data.fd;
      if (fd == timer_fd_.Get() && (events[idx].events & EPOLLIN) != 0) {
        DrainTimerFd();
        FireExpiredTimers();
        continue;
      }
      const auto it = fds_.find(fd);
      if (it != fds_.end()) {
        // A callback may remove its own registration while it is running.
        auto callback = it->second.callback;
        const CallFrame frame{*this};
        (*callback)(events[idx].events);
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

  std::string out =
      StrCat({"EventLoop pending state: ", std::to_string(pending_ops.size()),
              " pending ops, ", std::to_string(timers_.size()), " timers, ",
              std::to_string(watched.size()), " watched fds"});

  StrAppend(out, {"\npending ops (", std::to_string(pending_ops.size()), ")"});
  if (!pending_ops.empty()) {
    out += ':';
  }
  for (const OpId op : pending_ops) {
    StrAppend(out, {" ", std::to_string(op)});
  }

  StrAppend(out, {"\ntimers (", std::to_string(timers_.size()), ")"});
  if (!timers_.empty()) {
    out += ": next deadline ";
    out += DescribeDeadlineDistance(timers_.begin()->deadline, now);
    if (overdue > 0) {
      StrAppend(out, {" (", std::to_string(overdue), " overdue)"});
    }
    // timers_ is ordered by (deadline, seq): equal deadlines list in
    // schedule order.
    for (const TimerEntry& timer : timers_) {
      StrAppend(out, {"\n  timer ", std::to_string(timer.id), ": ",
                      DescribeDeadlineDistance(timer.deadline, now)});
    }
  }

  StrAppend(out, {"\nwatched fds (", std::to_string(watched.size()), ")"});
  for (const auto& [fd, events] : watched) {
    StrAppend(out, {"\n  fd ", std::to_string(fd), ": ",
                    DescribeEpollEvents(events)});
  }

  return out;
}

}  // namespace pike
