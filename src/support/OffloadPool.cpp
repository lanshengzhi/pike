#include "pike/support/OffloadPool.hpp"

#include "pike/support/UniqueFd.hpp"

#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <signal.h>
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

}  // namespace

struct OffloadPool::Impl {
  struct PendingJob {
    std::shared_ptr<detail::OffloadJobTicket> ticket{};
    std::move_only_function<void()> compute{};
    std::move_only_function<void()> complete_on_loop{};
  };

  EventLoop& loop;
  UniqueFd event_fd{};
  bool inline_mode{false};

  std::mutex mutex{};
  std::condition_variable cv{};
  bool stopping{false};
  std::deque<PendingJob> pending{};
  std::vector<std::move_only_function<void()>> completed{};
  std::vector<std::thread> workers{};

  // Accessed exclusively on the EventLoop thread when `inline_mode` is true.
  std::deque<PendingJob> inline_pending{};

  explicit Impl(EventLoop& loop_ref, UniqueFd efd, bool is_inline) noexcept
      : loop(loop_ref), event_fd(std::move(efd)), inline_mode(is_inline) {}

  ~Impl() { Shutdown(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void SignalEventFd() const noexcept {
    if (!event_fd) {
      return;
    }
    const std::uint64_t one = 1;
    while (::write(event_fd.Get(), &one, sizeof(one)) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
  }

  void DrainEventFd() const noexcept {
    if (!event_fd) {
      return;
    }
    std::uint64_t counter = 0;
    while (::read(event_fd.Get(), &counter, sizeof(counter)) ==
           static_cast<ssize_t>(sizeof(counter))) {
    }
  }

  void WorkerLoop() {
    while (true) {
      PendingJob job;
      {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this]() { return stopping || !pending.empty(); });
        if (stopping && pending.empty()) {
          return;
        }
        job = std::move(pending.front());
        pending.pop_front();
      }

      if (!job.ticket ||
          !job.ticket->abandoned.load(std::memory_order_acquire)) {
        if (job.compute) {
          job.compute();
        }
      }

      bool should_signal = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (!stopping && job.complete_on_loop &&
            (!job.ticket ||
             !job.ticket->abandoned.load(std::memory_order_acquire))) {
          completed.push_back(std::move(job.complete_on_loop));
          should_signal = true;
        }
      }
      if (should_signal) {
        SignalEventFd();
      }
    }
  }

  void OnEventFdReady() {
    DrainEventFd();

    if (inline_mode) {
      std::deque<PendingJob> batch;
      batch.swap(inline_pending);
      for (PendingJob& job : batch) {
        if (job.ticket &&
            job.ticket->abandoned.load(std::memory_order_acquire)) {
          continue;
        }
        if (job.compute) {
          job.compute();
        }
        if (job.complete_on_loop &&
            (!job.ticket ||
             !job.ticket->abandoned.load(std::memory_order_acquire))) {
          job.complete_on_loop();
        }
      }
      return;
    }

    std::vector<std::move_only_function<void()>> batch;
    {
      std::lock_guard<std::mutex> lock(mutex);
      batch.swap(completed);
    }
    for (auto& done : batch) {
      if (done) {
        done();
      }
    }
  }

  void Shutdown() noexcept {
    if (event_fd.Valid()) {
      (void)loop.RemoveFd(event_fd.Get());
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
      pending.clear();
    }
    cv.notify_all();
    for (std::thread& worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers.clear();
    {
      std::lock_guard<std::mutex> lock(mutex);
      completed.clear();
    }
    inline_pending.clear();
    (void)event_fd.Close();
  }
};

OffloadPool::OffloadPool(PassKey, std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

OffloadPool::~OffloadPool() = default;

Result<std::unique_ptr<OffloadPool>> OffloadPool::Create(
    EventLoop& loop, std::size_t num_threads) {
  UniqueFd efd{::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
  if (!efd) {
    return Fail(ErrorCode::kIoError,
                std::string{"eventfd failed: "} + std::strerror(errno))
        .WithSysOrHttpCode(errno);
  }

  const int raw_efd = efd.Get();
  const bool is_inline = (num_threads == 0);
  auto impl = std::make_unique<Impl>(loop, std::move(efd), is_inline);
  Impl* raw_impl = impl.get();

  const Status reg = loop.RegisterFd(
      raw_efd, EPOLLIN,
      [raw_impl](std::uint32_t) { raw_impl->OnEventFdReady(); });
  if (!reg.has_value()) {
    (void)impl->event_fd.Close();
    return std::unexpected(reg.error());
  }

  if (!is_inline) {
    // Block asynchronous signals (e.g. SIGWINCH, SIGTSTP) while spawning
    // worker threads so they inherit the blocked mask atomically and never
    // steal process-directed signals from the EventLoop thread's signalfd.
    const sigset_t worker_mask = BuildWorkerSignalMask();
    sigset_t prev_mask{};
    const bool mask_swapped =
        (::pthread_sigmask(SIG_SETMASK, &worker_mask, &prev_mask) == 0);
    impl->workers.reserve(num_threads);
    for (std::size_t i = 0; i < num_threads; ++i) {
      impl->workers.emplace_back([raw_impl]() { raw_impl->WorkerLoop(); });
    }
    if (mask_swapped) {
      (void)::pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
    }
  }

  return std::make_unique<OffloadPool>(PassKey{}, std::move(impl));
}

Result<std::unique_ptr<OffloadPool>> OffloadPool::CreateInline(
    EventLoop& loop) {
  return Create(loop, 0);
}

bool OffloadPool::IsInline() const noexcept { return impl_->inline_mode; }

std::size_t OffloadPool::ThreadCount() const noexcept {
  return impl_->workers.size();
}

void OffloadPool::RunParallelSlices(
    std::size_t max_workers, std::size_t item_count,
    const std::function<void(std::size_t worker_id, std::size_t worker_count)>&
        fn) {
  if (item_count == 0U || !fn) return;
  const std::size_t hw =
      std::max<std::size_t>(1U, std::thread::hardware_concurrency());
  const std::size_t workers =
      std::min<std::size_t>({max_workers, hw, item_count});
  if (workers <= 1U) {
    fn(0U, 1U);
    return;
  }
  const sigset_t worker_mask = BuildWorkerSignalMask();
  sigset_t prev_mask{};
  const bool mask_swapped =
      (::pthread_sigmask(SIG_SETMASK, &worker_mask, &prev_mask) == 0);
  std::vector<std::thread> threads;
  threads.reserve(workers - 1U);
  for (std::size_t t = 1U; t < workers; ++t) {
    threads.emplace_back([&fn, t, workers]() { fn(t, workers); });
  }
  if (mask_swapped) {
    (void)::pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  fn(0U, workers);
  for (std::thread& th : threads) {
    if (th.joinable()) th.join();
  }
}

EventLoop& OffloadPool::Loop() const noexcept { return impl_->loop; }

void OffloadPool::SubmitJob(std::shared_ptr<detail::OffloadJobTicket> ticket,
                            std::move_only_function<void()> compute,
                            std::move_only_function<void()> complete_on_loop) {
  if (impl_->inline_mode) {
    impl_->inline_pending.push_back(Impl::PendingJob{
        .ticket = std::move(ticket),
        .compute = std::move(compute),
        .complete_on_loop = std::move(complete_on_loop),
    });
    impl_->SignalEventFd();
    return;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->stopping) {
      return;
    }
    impl_->pending.push_back(Impl::PendingJob{
        .ticket = std::move(ticket),
        .compute = std::move(compute),
        .complete_on_loop = std::move(complete_on_loop),
    });
  }
  impl_->cv.notify_one();
}

}  // namespace pike
