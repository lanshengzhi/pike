#include "GitStatus.hpp"

#include <sys/epoll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr auto kWatchDebounceDelay = pike::EventLoop::Milliseconds{500};
constexpr auto kGitFallbackTimeout = std::chrono::seconds{5};
constexpr std::string_view kRefsHeadsPrefix = "ref: refs/heads/";
constexpr std::string_view kGitDirPrefix = "gitdir: ";
constexpr std::string_view kDetachedBranch = "detached";

std::string TrimAsciiCopy(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                         text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::optional<std::string> ReadSmallFileTrimmed(
    const std::filesystem::path& path, std::size_t max_bytes) {
  const std::string path_str = path.string();
  pike::UniqueFile file = pike::OpenFile(path_str.c_str(), "rb");
  if (file == nullptr) {
    return std::nullopt;
  }
  std::string content;
  std::array<char, 1024> buf{};
  while (content.size() < max_bytes) {
    const std::size_t want = std::min(buf.size(), max_bytes - content.size());
    const std::size_t n = std::fread(buf.data(), 1, want, file.get());
    if (n > 0) {
      content.append(buf.data(), n);
    }
    if (n < want) {
      break;
    }
  }
  const bool err = std::ferror(file.get()) != 0;
  (void)pike::CloseFile(file);
  if (err) {
    return std::nullopt;
  }
  return TrimAsciiCopy(content);
}

std::filesystem::path StripTrailingEmptyComponent(std::filesystem::path p) {
  p = p.lexically_normal();
  while (p.has_relative_path() && p.filename().empty()) {
    p = p.parent_path();
  }
  return p;
}

std::filesystem::path NormalizeAbsoluteDir(std::string_view cwd) {
  std::error_code ec;
  std::filesystem::path dir =
      std::filesystem::absolute(std::filesystem::path{cwd}, ec);
  if (ec) {
    dir = std::filesystem::path{cwd};
  }
  return StripTrailingEmptyComponent(std::move(dir));
}

std::optional<GitPaths> ResolveWorktreeGitPaths(
    const std::filesystem::path& repo_dir,
    const std::filesystem::path& dot_git_file) {
  const auto content = ReadSmallFileTrimmed(dot_git_file, 8192);
  if (!content.has_value() || !content->starts_with(kGitDirPrefix)) {
    return std::nullopt;
  }
  const std::string raw_gitdir =
      TrimAsciiCopy(std::string_view{*content}.substr(kGitDirPrefix.size()));
  if (raw_gitdir.empty()) {
    return std::nullopt;
  }
  std::filesystem::path git_dir{raw_gitdir};
  git_dir = StripTrailingEmptyComponent(
      git_dir.is_relative() ? (repo_dir / git_dir) : git_dir);

  const std::filesystem::path head_path = git_dir / "HEAD";
  std::error_code ec;
  if (!std::filesystem::exists(head_path, ec) || ec) {
    return std::nullopt;
  }

  std::filesystem::path common_dir = git_dir;
  const std::filesystem::path commondir_file = git_dir / "commondir";
  ec.clear();
  if (std::filesystem::exists(commondir_file, ec) && !ec) {
    if (const auto common_raw = ReadSmallFileTrimmed(commondir_file, 4096);
        common_raw.has_value() && !common_raw->empty()) {
      const std::filesystem::path rel_common{*common_raw};
      common_dir = StripTrailingEmptyComponent(
          rel_common.is_relative() ? (git_dir / rel_common) : rel_common);
    }
  }
  return GitPaths{
      .repo_dir = repo_dir.string(),
      .common_git_dir = common_dir.string(),
      .head_path = head_path.string(),
  };
}

}  // namespace

std::optional<GitPaths> FindGitPaths(std::string_view cwd) {
  if (cwd.empty()) {
    return std::nullopt;
  }
  std::filesystem::path dir = NormalizeAbsoluteDir(cwd);
  while (!dir.empty()) {
    const std::filesystem::path git_path = dir / ".git";
    std::error_code ec;
    const std::filesystem::file_status st =
        std::filesystem::status(git_path, ec);
    if (!ec && st.type() == std::filesystem::file_type::regular) {
      if (auto resolved = ResolveWorktreeGitPaths(dir, git_path);
          resolved.has_value()) {
        return resolved;
      }
    } else if (!ec && st.type() == std::filesystem::file_type::directory) {
      const std::filesystem::path head_path = git_path / "HEAD";
      ec.clear();
      if (std::filesystem::exists(head_path, ec) && !ec) {
        return GitPaths{
            .repo_dir = dir.string(),
            .common_git_dir = git_path.string(),
            .head_path = head_path.string(),
        };
      }
    }
    const std::filesystem::path parent = dir.parent_path();
    if (parent == dir) {
      break;
    }
    dir = parent;
  }
  return std::nullopt;
}

GitHeadRead InspectGitHead(const GitPaths& paths) {
  if (paths.head_path.empty()) {
    return {};
  }
  const auto content = ReadSmallFileTrimmed(paths.head_path, 4096);
  if (!content.has_value() || content->empty()) {
    return {};
  }
  if (content->starts_with(kRefsHeadsPrefix)) {
    const std::string_view branch =
        std::string_view{*content}.substr(kRefsHeadsPrefix.size());
    if (branch == ".invalid") {
      return GitHeadRead{
          .kind = GitHeadReadKind::kNeedsGitFallback,
          .branch = std::nullopt,
      };
    }
    if (branch.empty()) {
      return GitHeadRead{
          .kind = GitHeadReadKind::kResolved,
          .branch = std::string{kDetachedBranch},
      };
    }
    return GitHeadRead{
        .kind = GitHeadReadKind::kResolved,
        .branch = std::string{branch},
    };
  }
  return GitHeadRead{
      .kind = GitHeadReadKind::kResolved,
      .branch = std::string{kDetachedBranch},
  };
}

std::optional<std::string> ReadGitHeadBranch(const GitPaths& paths) {
  GitHeadRead head = InspectGitHead(paths);
  if (head.kind == GitHeadReadKind::kResolved) {
    return std::move(head.branch);
  }
  return std::nullopt;
}

GitStatusWatcher::GitStatusWatcher(pike::EventLoop& loop)
    : loop_(loop), proc_driver_(loop) {}

GitStatusWatcher::~GitStatusWatcher() noexcept { Stop(); }

void GitStatusWatcher::Start(std::string_view cwd, ChangeCallback on_change) {
  Stop();
  lifetime_.Reset(this);
  on_change_ = std::move(on_change);
  started_ = true;
  ApplyCwd(cwd);
}

void GitStatusWatcher::ResetWatchAndPendingWork() noexcept {
  ++epoch_;
  refresh_pending_ = false;
  if (debounce_timer_.has_value()) {
    (void)loop_.CancelTimer(*debounce_timer_);
    debounce_timer_.reset();
  }
  if (fallback_proc_op_.has_value()) {
    (void)proc_driver_.Cancel(*fallback_proc_op_);
    fallback_proc_op_.reset();
  }
  ClearWatches();
}

void GitStatusWatcher::SetCwd(std::string_view cwd) {
  if (started_ && cwd == cwd_) {
    return;
  }
  if (!started_) {
    cwd_ = std::string{cwd};
    return;
  }
  ResetWatchAndPendingWork();
  ApplyCwd(cwd);
}

void GitStatusWatcher::Stop() noexcept {
  lifetime_.Invalidate();
  started_ = false;
  ResetWatchAndPendingWork();
  on_change_ = {};
}

void GitStatusWatcher::ApplyCwd(std::string_view cwd) {
  cwd_ = std::string{cwd};
  git_paths_ = FindGitPaths(cwd_);
  branch_.reset();
  if (!git_paths_.has_value()) {
    return;
  }
  SetupWatches();
  RefreshNow(/*notify_on_change=*/false);
}

void GitStatusWatcher::ClearWatches() noexcept {
  if (inotify_fd_.Valid()) {
    if (head_wd_ >= 0) {
      (void)::inotify_rm_watch(inotify_fd_.Get(), head_wd_);
      head_wd_ = -1;
    }
    if (reftable_wd_ >= 0) {
      (void)::inotify_rm_watch(inotify_fd_.Get(), reftable_wd_);
      reftable_wd_ = -1;
    }
    (void)loop_.RemoveFd(inotify_fd_.Get());
    (void)inotify_fd_.Close();
  }
}

void GitStatusWatcher::SetupWatches() {
  ClearWatches();
  if (!git_paths_.has_value()) {
    return;
  }

  inotify_fd_.Reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
  if (!inotify_fd_) {
    return;
  }

  constexpr std::uint32_t kWatchMask = IN_CLOSE_WRITE | IN_MOVED_TO |
                                       IN_CREATE | IN_DELETE | IN_MODIFY |
                                       IN_ATTRIB;
  const std::string head_dir =
      std::filesystem::path{git_paths_->head_path}.parent_path().string();
  if (!head_dir.empty()) {
    head_wd_ =
        ::inotify_add_watch(inotify_fd_.Get(), head_dir.c_str(), kWatchMask);
  }

  const std::filesystem::path reftable_dir =
      std::filesystem::path{git_paths_->common_git_dir} / "reftable";
  std::error_code ec;
  const std::filesystem::file_status st =
      std::filesystem::status(reftable_dir, ec);
  if (!ec && st.type() == std::filesystem::file_type::directory) {
    const std::string reftable_str = reftable_dir.string();
    reftable_wd_ = ::inotify_add_watch(inotify_fd_.Get(), reftable_str.c_str(),
                                       kWatchMask);
  }

  if (head_wd_ < 0 && reftable_wd_ < 0) {
    (void)inotify_fd_.Close();
    return;
  }

  const Status reg =
      loop_.RegisterFd(inotify_fd_.Get(), EPOLLIN,
                       [self = lifetime_.Weak()](std::uint32_t /*events*/) {
                         if (auto* watcher = self.Get(); watcher != nullptr) {
                           watcher->OnInotifyReadable();
                         }
                       });
  if (!reg.has_value()) {
    (void)inotify_fd_.Close();
    head_wd_ = -1;
    reftable_wd_ = -1;
  }
}

void GitStatusWatcher::OnInotifyReadable() {
  if (!inotify_fd_ || !started_) {
    return;
  }
  bool should_refresh = false;
  alignas(struct inotify_event) std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = ::read(inotify_fd_.Get(), buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (n == 0) {
      break;
    }
    ssize_t offset = 0;
    while (offset + static_cast<ssize_t>(sizeof(struct inotify_event)) <= n) {
      struct inotify_event ev{};
      std::memcpy(&ev, buf.data() + offset, sizeof(ev));
      std::string_view name;
      if (ev.len > 0 &&
          offset + static_cast<ssize_t>(sizeof(ev) + ev.len) <= n) {
        const char* raw_name = buf.data() + offset + sizeof(ev);
        const std::size_t max_len = static_cast<std::size_t>(ev.len);
        const char* nul =
            static_cast<const char*>(std::memchr(raw_name, '\0', max_len));
        name = std::string_view{
            raw_name, nul != nullptr ? static_cast<std::size_t>(nul - raw_name)
                                     : max_len};
      }
      if ((ev.mask & IN_Q_OVERFLOW) != 0 ||
          (reftable_wd_ >= 0 && ev.wd == reftable_wd_) ||
          (head_wd_ >= 0 && ev.wd == head_wd_ &&
           (name.empty() || name == "HEAD" ||
            (ev.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0))) {
        should_refresh = true;
      }
      offset += static_cast<ssize_t>(sizeof(ev) + ev.len);
    }
  }
  if (should_refresh) {
    ScheduleRefresh();
  }
}

void GitStatusWatcher::ScheduleRefresh() {
  if (!started_) {
    return;
  }
  if (fallback_proc_op_.has_value()) {
    refresh_pending_ = true;
    return;
  }
  if (debounce_timer_.has_value()) {
    (void)loop_.CancelTimer(*debounce_timer_);
    debounce_timer_.reset();
  }
  debounce_timer_ = loop_.ScheduleTimerAfter(
      kWatchDebounceDelay,
      [self = lifetime_.Weak(), expected_epoch = epoch_]() {
        auto* watcher = self.Get();
        if (watcher == nullptr || !watcher->started_ ||
            expected_epoch != watcher->epoch_) {
          return;
        }
        watcher->debounce_timer_.reset();
        watcher->RefreshNow(/*notify_on_change=*/true);
      });
}

void GitStatusWatcher::RefreshNow(bool notify_on_change) {
  if (!started_ || !git_paths_.has_value()) {
    UpdateBranch(std::nullopt, notify_on_change);
    return;
  }
  GitHeadRead head = InspectGitHead(*git_paths_);
  if (head.kind == GitHeadReadKind::kResolved) {
    UpdateBranch(std::move(head.branch), notify_on_change);
    return;
  }
  if (head.kind == GitHeadReadKind::kUnavailable) {
    UpdateBranch(std::nullopt, notify_on_change);
    return;
  }
  SpawnGitFallback();
}

void GitStatusWatcher::SpawnGitFallback() {
  if (!started_ || !git_paths_.has_value()) {
    return;
  }
  if (fallback_proc_op_.has_value()) {
    refresh_pending_ = true;
    return;
  }
  pike::ProcDriver::SpawnConfig cfg;
  cfg.max_output_bytes = 4096;
  cfg.retain_output = true;
  cfg.deadline = pike::EventLoop::Now() + kGitFallbackTimeout;
  cfg.working_directory = git_paths_->repo_dir;

  const std::uint64_t expected_epoch = epoch_;
  auto spawned = proc_driver_.Spawn(
      {"git", "--no-optional-locks", "symbolic-ref", "--quiet", "--short",
       "HEAD"},
      std::move(cfg), [](pike::ProcDriver::Stream, std::string_view) {},
      [self = lifetime_.Weak(), expected_epoch](
          pike::OpId op, const pike::ProcDriver::Outcome& outcome) {
        auto* watcher = self.Get();
        if (watcher == nullptr || !watcher->started_ ||
            expected_epoch != watcher->epoch_) {
          return;
        }
        if (watcher->fallback_proc_op_.has_value() &&
            *watcher->fallback_proc_op_ == op) {
          watcher->fallback_proc_op_.reset();
        }
        std::optional<std::string> resolved;
        if (outcome.reason == pike::ProcDriver::ExitReason::kExited) {
          if (outcome.exit_code == 0) {
            std::string trimmed = TrimAsciiCopy(outcome.stdout_data);
            resolved = trimmed.empty() ? std::string{kDetachedBranch}
                                       : std::move(trimmed);
          } else {
            resolved = std::string{kDetachedBranch};
          }
        }
        watcher->UpdateBranch(std::move(resolved), /*notify_on_change=*/true);
        if (watcher->refresh_pending_ && watcher->started_) {
          watcher->refresh_pending_ = false;
          watcher->ScheduleRefresh();
        }
      });
  if (spawned.has_value()) {
    fallback_proc_op_ = *spawned;
  }
}

void GitStatusWatcher::UpdateBranch(std::optional<std::string> next_branch,
                                    bool notify_on_change) {
  const bool changed = branch_ != next_branch;
  branch_ = std::move(next_branch);
  if (changed && notify_on_change && on_change_) {
    on_change_();
  }
}

}  // namespace pike::tui
