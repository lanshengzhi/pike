#include "pike/support/OffloadPool.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike {
namespace {

sigset_t BuildWorkerSignalMask() noexcept {
  sigset_t mask{};
  sigfillset(&mask);
  // Keep synchronous fault signals unblocked so fatal crashes surface cleanly.
  sigdelset(&mask, SIGSEGV);
  sigdelset(&mask, SIGBUS);
  sigdelset(&mask, SIGFPE);
  sigdelset(&mask, SIGILL);
  sigdelset(&mask, SIGABRT);
  sigdelset(&mask, SIGTRAP);
  sigdelset(&mask, SIGSYS);
  return mask;
}

std::size_t AvailableWorkers() noexcept {
  cpu_set_t affinity{};
  std::size_t cpus = ::sched_getaffinity(0, sizeof(affinity), &affinity) == 0
                         ? static_cast<std::size_t>(CPU_COUNT(&affinity))
                         : std::thread::hardware_concurrency();
  // A container may have a quota smaller than its affinity mask.
  UniqueFd quota{::open("/sys/fs/cgroup/cpu.max", O_RDONLY | O_CLOEXEC)};
  std::array<char, 64> buffer{};
  if (quota) {
    const auto size = ::read(quota.Get(), buffer.data(), buffer.size());
    if (size > 0) {
      const char* end = buffer.data() + size;
      std::size_t limit = 0;
      std::size_t period = 0;
      const auto parsed = std::from_chars(buffer.data(), end, limit);
      if (parsed.ec == std::errc{} && parsed.ptr < end && *parsed.ptr == ' ' &&
          std::from_chars(parsed.ptr + 1, end, period).ec == std::errc{} &&
          period > 0) {
        cpus = std::min(cpus, limit / period + (limit % period != 0 ? 1U : 0U));
      }
    }
  }
  return std::clamp<std::size_t>(cpus, 2, 4);
}

}  // namespace

struct OffloadPool::Impl {
  struct PendingJob {
    std::shared_ptr<detail::OffloadJobTicket> ticket;
    JobKind kind;
    EventLoop::Deadline deadline;
    std::vector<std::string> write_paths;
    std::move_only_function<void()> compute;
    std::move_only_function<void()> complete_on_loop;
  };

  EventLoop& loop;
  UniqueFd event_fd;
  const std::size_t thread_count;
  const EventLoop::Milliseconds worker_wait;
  std::mutex mutex{};
  std::condition_variable cv{};
  bool stopping{false};
  std::size_t running_searches{0};
  std::size_t live_workers{0};
  std::deque<PendingJob> pending{};
  std::vector<std::move_only_function<void()>> completed{};
  std::vector<std::vector<std::string>> active_writes;
  std::vector<std::thread> workers{};

  Impl(EventLoop& owner, UniqueFd fd, std::size_t threads,
       EventLoop::Milliseconds wait)
      : loop(owner),
        event_fd(std::move(fd)),
        thread_count(threads),
        worker_wait(wait),
        live_workers(threads),
        active_writes(threads) {}

  void SignalEventFd() const noexcept {
    const std::uint64_t one = 1;
    while (::write(event_fd.Get(), &one, sizeof(one)) < 0 && errno == EINTR) {
    }
  }

  auto NextJob() {
    // Skip a search at the head while the reservation is in use. Only the
    // worker that actually finishes a search can return its slot.
    const auto search_limit = std::max<std::size_t>(1, thread_count - 1);
    return std::ranges::find_if(pending, [this,
                                          search_limit](const PendingJob& job) {
      return job.kind == JobKind::kGeneral || running_searches < search_limit;
    });
  }

  void WorkerLoop(std::size_t index) {
    std::unique_lock lock(mutex);
    while (true) {
      cv.wait(lock, [this] { return stopping || NextJob() != pending.end(); });
      if (stopping || loop.IsCleaningUp()) break;
      const auto next = NextJob();
      PendingJob job = std::move(*next);
      pending.erase(next);
      if (job.ticket->abandoned.load(std::memory_order_acquire)) continue;
      // A delayed reactor cannot let a job start after its deadline.
      if (EventLoop::Now() >= job.deadline) {
        job.ticket->expired = true;
      } else {
        if (job.kind == JobKind::kSearch) ++running_searches;
        active_writes[index] = std::move(job.write_paths);
        lock.unlock();
        job.compute();
        lock.lock();
        active_writes[index].clear();
        if (job.kind == JobKind::kSearch) {
          --running_searches;
          cv.notify_all();
        }
      }
      if (!stopping && !job.ticket->abandoned.load(std::memory_order_acquire)) {
        completed.push_back(std::move(job.complete_on_loop));
        SignalEventFd();
      }
    }
    --live_workers;
    cv.notify_all();
  }

  std::optional<PendingJob> RemovePending(
      const std::shared_ptr<detail::OffloadJobTicket>& ticket) {
    std::lock_guard lock(mutex);
    const auto job = std::ranges::find(pending, ticket, &PendingJob::ticket);
    if (job == pending.end()) return std::nullopt;
    auto removed = std::move(*job);
    pending.erase(job);
    return removed;
  }

  void Expire(const std::shared_ptr<detail::OffloadJobTicket>& ticket) {
    auto job = RemovePending(ticket);
    if (!job) return;
    ticket->expired = true;
    if (!ticket->abandoned.load(std::memory_order_acquire))
      job->complete_on_loop();
  }

  void OnEventFdReady() {
    std::uint64_t counter = 0;
    while (::read(event_fd.Get(), &counter, sizeof(counter)) ==
           static_cast<ssize_t>(sizeof(counter))) {
    }
    if (thread_count == 0) {
      std::deque<PendingJob> batch;
      batch.swap(pending);
      for (auto& job : batch) {
        if (stopping || job.ticket->abandoned.load(std::memory_order_acquire))
          continue;
        job.compute();
        if (!job.ticket->abandoned.load(std::memory_order_acquire))
          job.complete_on_loop();
      }
      return;
    }
    std::vector<std::move_only_function<void()>> batch;
    {
      std::lock_guard lock(mutex);
      batch.swap(completed);
    }
    for (auto& done : batch) done();
  }

  void Shutdown() noexcept {
    (void)loop.RemoveFd(event_fd.Get());
    std::deque<PendingJob> discarded;
    std::vector<std::move_only_function<void()>> callbacks;
    std::unique_lock lock(mutex);
    stopping = true;
    discarded.swap(pending);
    callbacks.swap(completed);
    cv.notify_all();
    const auto stop_at =
        loop.IsCleaningUp()
            ? loop.CleanupDeadline()
            : EventLoop::DeadlineAfter(EventLoop::kCleanupTimeout);
    // Never block a dispatch. A late worker owns only its job and this state.
    if (!loop.IsPumping()) {
      (void)cv.wait_until(lock, stop_at, [this] { return live_workers == 0; });
    }
    const bool finished = live_workers == 0;
    if (!finished) {
      std::fprintf(stderr, "Pike stopped waiting for %zu worker(s)\n",
                   live_workers);
      for (const auto& paths : active_writes) {
        for (const auto& path : paths) {
          json::Writer escaped;
          escaped.Elem(path);
          std::fprintf(stderr, "Unknown write outcome: %s\n",
                       escaped.Finish().c_str());
        }
      }
    }
    lock.unlock();
    for (auto& worker : workers) {
      if (finished)
        worker.join();
      else
        worker.detach();
    }
    workers.clear();
    (void)event_fd.Close();
  }
};

OffloadPool::OffloadPool(PassKey, std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

OffloadPool::~OffloadPool() { impl_->Shutdown(); }

Result<std::unique_ptr<OffloadPool>> OffloadPool::Create(EventLoop& loop) {
  return Create(loop, AvailableWorkers());
}

Result<std::unique_ptr<OffloadPool>> OffloadPool::Create(
    EventLoop& loop, std::size_t num_threads,
    EventLoop::Milliseconds worker_wait) {
  UniqueFd efd{::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
  if (!efd) {
    return Fail(ErrorCode::kIoError,
                std::string{"eventfd failed: "} + std::strerror(errno))
        .WithSysOrHttpCode(errno);
  }
  auto impl =
      std::make_shared<Impl>(loop, std::move(efd), num_threads, worker_wait);
  PIKE_TRY(loop.RegisterFd(impl->event_fd.Get(), EPOLLIN,
                           [impl](std::uint32_t) { impl->OnEventFdReady(); }));
  if (num_threads != 0) {
    // Inherit the blocked mask atomically so workers never steal signals from
    // the reactor's signalfd.
    const sigset_t worker_mask = BuildWorkerSignalMask();
    sigset_t prev_mask{};
    const bool mask_swapped =
        (::pthread_sigmask(SIG_SETMASK, &worker_mask, &prev_mask) == 0);
    impl->workers.reserve(num_threads);
    for (std::size_t i = 0; i < num_threads; ++i) {
      impl->workers.emplace_back([impl, i] { impl->WorkerLoop(i); });
    }
    if (mask_swapped) (void)::pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  return std::make_unique<OffloadPool>(PassKey{}, std::move(impl));
}

Result<std::unique_ptr<OffloadPool>> OffloadPool::CreateInline(
    EventLoop& loop) {
  return Create(loop, 0);
}

bool OffloadPool::IsInline() const noexcept { return impl_->thread_count == 0; }
std::size_t OffloadPool::ThreadCount() const noexcept {
  return impl_->thread_count;
}
EventLoop& OffloadPool::Loop() const noexcept { return impl_->loop; }

bool OffloadPool::Withdraw(
    const std::weak_ptr<Impl>& pool,
    const std::shared_ptr<detail::OffloadJobTicket>& ticket) {
  auto owner = pool.lock();
  return owner && owner->RemovePending(ticket).has_value();
}

bool OffloadPool::SubmitJob(std::shared_ptr<detail::OffloadJobTicket> ticket,
                            JobKind kind, bool limit_worker_wait,
                            std::vector<std::string> write_paths,
                            std::move_only_function<void()> compute,
                            std::move_only_function<void()> complete_on_loop) {
  if (Loop().IsCleaningUp()) return false;
  std::lock_guard lock(impl_->mutex);
  const auto deadline = limit_worker_wait && !IsInline()
                            ? EventLoop::DeadlineAfter(impl_->worker_wait)
                            : EventLoop::Deadline::max();
  if (deadline != EventLoop::Deadline::max()) {
    ticket->wait_timer =
        Loop().ScheduleTimer(deadline, [weak = std::weak_ptr{impl_}, ticket] {
          ticket->wait_timer = 0;
          if (auto pool = weak.lock()) pool->Expire(ticket);
        });
  }
  impl_->pending.push_back(Impl::PendingJob{
      std::move(ticket), kind, deadline, std::move(write_paths),
      std::move(compute), std::move(complete_on_loop)});
  if (IsInline())
    impl_->SignalEventFd();
  else
    impl_->cv.notify_all();
  return true;
}

}  // namespace pike
