#include "pike/support/OffloadPool.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike {
namespace {

constexpr std::size_t kMaxJobs = 64;
constexpr std::size_t kMaxQueuedBytes = std::size_t{4} * 1024 * 1024;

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

std::size_t CpuQuota(const std::filesystem::path& dir, std::size_t cpus) {
  UniqueFd quota{::open((dir / "cpu.max").c_str(), O_RDONLY | O_CLOEXEC)};
  if (!quota) return cpus;
  std::array<char, 64> buffer{};
  const auto size = ::read(quota.Get(), buffer.data(), buffer.size());
  if (size <= 0) return cpus;
  const char* end = buffer.data() + size;
  std::size_t limit = 0;
  std::size_t period = 0;
  const auto parsed = std::from_chars(buffer.data(), end, limit);
  if (parsed.ec != std::errc{} || parsed.ptr == end || *parsed.ptr != ' ')
    return cpus;
  if (std::from_chars(parsed.ptr + 1, end, period).ec != std::errc{} ||
      period == 0)
    return cpus;
  return std::min(cpus, limit / period + (limit % period != 0 ? 1U : 0U));
}

std::filesystem::path CurrentCgroup() {
  UniqueFd fd{::open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC)};
  if (!fd) return {};
  std::array<char, 4096> buffer{};
  const auto size = ::read(fd.Get(), buffer.data(), buffer.size());
  if (size <= 0) return {};
  std::string_view line{buffer.data(), static_cast<std::size_t>(size)};
  if (!line.starts_with("0::/")) return {};
  line.remove_prefix(4);
  const auto path = std::filesystem::path{line.substr(0, line.find('\n'))};
  if (path.is_absolute() ||
      std::ranges::any_of(path, [](const auto& part) { return part == ".."; }))
    return {};
  return path;
}

std::size_t AvailableWorkers() {
  cpu_set_t affinity{};
  std::size_t cpus = ::sched_getaffinity(0, sizeof(affinity), &affinity) == 0
                         ? static_cast<std::size_t>(CPU_COUNT(&affinity))
                         : std::thread::hardware_concurrency();
  // A nested cgroup inherits each ancestor's CPU quota.
  const std::filesystem::path root{"/sys/fs/cgroup"};
  auto dir = root / CurrentCgroup();
  while (dir != root) {
    cpus = CpuQuota(dir, cpus);
    dir = dir.parent_path();
  }
  cpus = CpuQuota(root, cpus);
  return std::clamp<std::size_t>(cpus, 2, 4);
}

}  // namespace

struct OffloadPool::Impl {
  struct PendingJob {
    std::shared_ptr<detail::OffloadJobTicket> ticket;
    JobKind kind;
    EventLoop::Deadline deadline;
    std::size_t queued_bytes;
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
  struct Completion {
    std::shared_ptr<detail::OffloadJobTicket> ticket;
    std::move_only_function<void()> done;
  };
  std::deque<PendingJob> pending{};
  std::deque<Completion> completed{};
  // A write is unresolved until the reactor receives its result. Returning
  // from rename or dropping a callback is not delivery.
  std::unordered_map<std::shared_ptr<detail::OffloadJobTicket>,
                     std::vector<std::string>>
      active_writes;
  std::size_t admitted{0};
  OpId shutdown_op{0};
  std::vector<std::thread> workers{};

  Impl(EventLoop& owner, UniqueFd fd, std::size_t threads,
       EventLoop::Milliseconds wait)
      : loop(owner),
        event_fd(std::move(fd)),
        thread_count(threads),
        worker_wait(wait),
        live_workers(threads) {}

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

  void WorkerLoop() {
    std::unique_lock lock(mutex);
    while (true) {
      cv.wait(lock, [this] { return stopping || NextJob() != pending.end(); });
      if (stopping || loop.IsCleaningUp()) break;
      const auto next = NextJob();
      PendingJob job = std::move(*next);
      pending.erase(next);
      if (job.ticket->abandoned.load(std::memory_order_acquire)) {
        --admitted;
        continue;
      }
      // A delayed reactor cannot let a job start after its deadline.
      if (EventLoop::Now() >= job.deadline) {
        job.ticket->expired = true;
      } else {
        if (job.kind == JobKind::kSearch) ++running_searches;
        if (!job.write_paths.empty())
          active_writes.emplace(job.ticket, std::move(job.write_paths));
        lock.unlock();
        job.compute();
        lock.lock();
        if (job.kind == JobKind::kSearch) {
          --running_searches;
          cv.notify_all();
        }
      }
      if (!stopping && !job.ticket->abandoned.load(std::memory_order_acquire)) {
        completed.push_back(
            {std::move(job.ticket), std::move(job.complete_on_loop)});
        SignalEventFd();
      } else {
        --admitted;
        if (!stopping && !loop.IsCleaningUp()) active_writes.erase(job.ticket);
      }
    }
    --live_workers;
    if (stopping && live_workers == 0) {
      if (shutdown_op != 0) SignalEventFd();
      cv.notify_all();
    }
  }

  std::optional<PendingJob> RemovePending(
      const std::shared_ptr<detail::OffloadJobTicket>& ticket) {
    std::lock_guard lock(mutex);
    const auto job = std::ranges::find(pending, ticket, &PendingJob::ticket);
    if (job == pending.end()) return std::nullopt;
    auto removed = std::move(*job);
    pending.erase(job);
    --admitted;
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
      admitted -= batch.size();
      for (auto& job : batch) {
        if (stopping || job.ticket->abandoned.load(std::memory_order_acquire))
          continue;
        job.compute();
        if (!job.ticket->abandoned.load(std::memory_order_acquire))
          job.complete_on_loop();
      }
      return;
    }
    std::deque<Completion> batch;
    {
      std::lock_guard lock(mutex);
      if (stopping && live_workers == 0 && shutdown_op != 0) {
        loop.Complete(std::exchange(shutdown_op, 0));
        return;
      }
      const auto count = std::min(completed.size(), kMaxJobs);
      for (std::size_t i = 0; i < count; ++i) {
        batch.push_back(std::move(completed.front()));
        completed.pop_front();
      }
      admitted -= count;
      if (!completed.empty()) SignalEventFd();
    }
    for (auto& completion : batch) {
      if (stopping) break;
      if (completion.ticket->abandoned.load(std::memory_order_acquire))
        continue;
      {
        std::lock_guard lock(mutex);
        active_writes.erase(completion.ticket);
      }
      completion.done();
    }
  }

  OpId BeginShutdown() {
    std::lock_guard lock(mutex);
    if (stopping) return shutdown_op;
    stopping = true;
    if (live_workers != 0) shutdown_op = loop.CreateOp();
    cv.notify_all();
    return shutdown_op;
  }

  void Shutdown() noexcept {
    (void)BeginShutdown();
    std::unique_lock lock(mutex);
    if (!loop.IsPumping() && !loop.IsCleaningUp()) {
      (void)cv.wait_until(lock,
                          EventLoop::DeadlineAfter(EventLoop::kCleanupTimeout),
                          [this] { return live_workers == 0; });
    }
    if (shutdown_op != 0) loop.Complete(std::exchange(shutdown_op, 0));
    const auto remaining = live_workers;
    auto unresolved = std::move(active_writes);
    lock.unlock();
    (void)loop.RemoveFd(event_fd.Get());
    pending.clear();
    completed.clear();
    if (remaining != 0) {
      EventLoop::WriteCleanupOutput(STDERR_FILENO,
                                    "Pike stopped waiting for workers\n");
    }
    for (const auto& [ticket, paths] : unresolved) {
      for (const auto& path : paths) {
        json::Writer escaped;
        escaped.Elem(path);
        EventLoop::WriteCleanupOutput(
            STDERR_FILENO, "Unknown write outcome: " + escaped.Finish() + "\n");
      }
    }
    for (auto& worker : workers) {
      if (remaining == 0)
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
      impl->workers.emplace_back([impl] { impl->WorkerLoop(); });
    }
    if (mask_swapped) (void)::pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  return std::make_unique<OffloadPool>(PassKey{}, std::move(impl));
}

Result<std::unique_ptr<OffloadPool>> OffloadPool::CreateInline(
    EventLoop& loop) {
  return Create(loop, 0);
}

OpId OffloadPool::BeginShutdown() { return impl_->BeginShutdown(); }

bool OffloadPool::IsInline() const noexcept { return impl_->thread_count == 0; }
std::size_t OffloadPool::ThreadCount() const noexcept {
  return impl_->thread_count;
}
EventLoop& OffloadPool::Loop() const noexcept { return impl_->loop; }

bool OffloadPool::Withdraw(
    const std::weak_ptr<Impl>& pool,
    const std::shared_ptr<detail::OffloadJobTicket>& ticket) {
  auto owner = pool.lock();
  if (!owner) return false;
  const auto removed = owner->RemovePending(ticket);
  if (!removed) return false;
  ticket->expired = EventLoop::Now() >= removed->deadline;
  return true;
}

Status OffloadPool::SubmitJob(
    std::shared_ptr<detail::OffloadJobTicket> ticket, JobKind kind,
    bool limit_worker_wait, std::size_t queued_bytes,
    std::vector<std::string> write_paths,
    std::move_only_function<void()> compute,
    std::move_only_function<void()> complete_on_loop) {
  if (Loop().IsCleaningUp() || impl_->stopping)
    return Fail(ErrorCode::kIoError, "offload pool is stopping");
  std::lock_guard lock(impl_->mutex);
  // The queued payload is the closure and extra path metadata. Domain buffers
  // already owned by the calling tool are transferred rather than copied here.
  for (const auto& path : write_paths) queued_bytes += path.size();
  if (limit_worker_wait && !IsInline()) {
    std::size_t total = queued_bytes;
    for (const auto& job : impl_->pending) total += job.queued_bytes;
    if (impl_->admitted >= kMaxJobs || total > kMaxQueuedBytes) {
      return Fail(ErrorCode::kBusy, "worker queue is full; tool did not run");
    }
  }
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
  ++impl_->admitted;
  impl_->pending.push_back(Impl::PendingJob{
      std::move(ticket), kind, deadline, queued_bytes, std::move(write_paths),
      std::move(compute), std::move(complete_on_loop)});
  if (IsInline())
    impl_->SignalEventFd();
  else
    impl_->cv.notify_all();
  return Ok();
}

}  // namespace pike
