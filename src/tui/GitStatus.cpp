#include "GitStatus.hpp"

#include "pike/support/StringUtils.hpp"

#include <sys/epoll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pike::tui {
namespace {

constexpr std::string_view kRefsHeadsPrefix = "ref: refs/heads/";
constexpr std::string_view kGitDirPrefix = "gitdir: ";
constexpr std::string_view kDetachedBranch = "detached";

std::optional<std::string> ReadSmallGitFile(const std::filesystem::path& path,
                                            std::size_t max_bytes) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec || sz > max_bytes) return std::nullopt;
  auto res = pike::ReadFileToString(path.string());
  return res ? std::optional<std::string>{std::string{pike::TrimAscii(*res)}}
             : std::nullopt;
}

std::filesystem::path StripTrailingEmpty(std::filesystem::path p) {
  p = p.lexically_normal();
  while (p.has_relative_path() && p.filename().empty()) p = p.parent_path();
  return p;
}

std::optional<GitPaths> ResolveWorktreeGitPaths(
    const std::filesystem::path& repo_dir, const std::filesystem::path& dot) {
  const auto content = ReadSmallGitFile(dot, 8192);
  if (!content || !content->starts_with(kGitDirPrefix)) return std::nullopt;
  const auto raw =
      pike::TrimAscii(std::string_view{*content}.substr(kGitDirPrefix.size()));
  if (raw.empty()) return std::nullopt;
  std::filesystem::path git_dir{raw};
  git_dir = StripTrailingEmpty(git_dir.is_relative() ? (repo_dir / git_dir)
                                                     : git_dir);
  const auto head = git_dir / "HEAD";
  std::error_code ec;
  if (!std::filesystem::exists(head, ec) || ec) return std::nullopt;
  auto common = git_dir;
  if (const auto raw_c = ReadSmallGitFile(git_dir / "commondir", 4096);
      raw_c && !raw_c->empty()) {
    std::filesystem::path rel{*raw_c};
    common = StripTrailingEmpty(rel.is_relative() ? (git_dir / rel) : rel);
  }
  return GitPaths{repo_dir.string(), common.string(), head.string()};
}

}  // namespace

std::optional<GitPaths> FindGitPaths(std::string_view cwd) {
  if (cwd.empty()) return std::nullopt;
  std::error_code ec;
  auto dir = std::filesystem::absolute(std::filesystem::path{cwd}, ec);
  if (ec) dir = std::filesystem::path{cwd};
  dir = StripTrailingEmpty(std::move(dir));
  while (!dir.empty()) {
    const auto git = dir / ".git";
    const auto st = std::filesystem::status(git, ec);
    if (!ec && st.type() == std::filesystem::file_type::regular) {
      if (auto r = ResolveWorktreeGitPaths(dir, git)) return r;
    } else if (!ec && st.type() == std::filesystem::file_type::directory) {
      const auto head = git / "HEAD";
      if (std::filesystem::exists(head, ec) && !ec) {
        return GitPaths{dir.string(), git.string(), head.string()};
      }
    }
    const auto parent = dir.parent_path();
    if (parent == dir) break;
    dir = parent;
  }
  return std::nullopt;
}

GitHeadRead InspectGitHead(const GitPaths& paths) {
  if (paths.head_path.empty()) return {};
  const auto content = ReadSmallGitFile(paths.head_path, 4096);
  if (!content || content->empty()) return {};
  if (content->starts_with(kRefsHeadsPrefix)) {
    const auto br = std::string_view{*content}.substr(kRefsHeadsPrefix.size());
    if (br == ".invalid") return {GitHeadReadKind::kNeedsGitFallback, {}};
    return {GitHeadReadKind::kResolved,
            std::string{br.empty() ? kDetachedBranch : br}};
  }
  return {GitHeadReadKind::kResolved, std::string{kDetachedBranch}};
}

std::optional<std::string> ReadGitHeadBranch(const GitPaths& paths) {
  auto head = InspectGitHead(paths);
  return head.kind == GitHeadReadKind::kResolved ? std::move(head.branch)
                                                 : std::nullopt;
}

GitStatusWatcher::GitStatusWatcher(pike::EventLoop& loop)
    : loop_(loop), proc_driver_(loop), debounce_timer_(loop) {}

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
  (void)debounce_timer_.Cancel();
  if (fallback_proc_op_) {
    (void)proc_driver_.Cancel(*fallback_proc_op_);
    fallback_proc_op_.reset();
  }
  ClearWatches();
}

void GitStatusWatcher::SetCwd(std::string_view cwd) {
  if (started_ && cwd == cwd_) return;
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
  if (!git_paths_) return;
  SetupWatches();
  RefreshNow(false);
}

void GitStatusWatcher::ClearWatches() noexcept {
  if (!inotify_fd_.Valid()) return;
  if (head_wd_ >= 0) {
    (void)::inotify_rm_watch(inotify_fd_.Get(), std::exchange(head_wd_, -1));
  }
  if (reftable_wd_ >= 0) {
    (void)::inotify_rm_watch(inotify_fd_.Get(),
                             std::exchange(reftable_wd_, -1));
  }
  (void)loop_.RemoveFd(inotify_fd_.Get());
  (void)inotify_fd_.Close();
}

void GitStatusWatcher::SetupWatches() {
  ClearWatches();
  if (!git_paths_) return;
  inotify_fd_.Reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
  if (!inotify_fd_) return;
  constexpr std::uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE |
                                  IN_DELETE | IN_MODIFY | IN_ATTRIB;
  if (const auto dir =
          std::filesystem::path{git_paths_->head_path}.parent_path().string();
      !dir.empty()) {
    head_wd_ = ::inotify_add_watch(inotify_fd_.Get(), dir.c_str(), kMask);
  }
  std::error_code ec;
  const auto reftable =
      std::filesystem::path{git_paths_->common_git_dir} / "reftable";
  if (std::filesystem::is_directory(reftable, ec) && !ec) {
    reftable_wd_ = ::inotify_add_watch(inotify_fd_.Get(),
                                       reftable.string().c_str(), kMask);
  }
  if ((head_wd_ < 0 && reftable_wd_ < 0) ||
      !loop_.RegisterFd(inotify_fd_.Get(), EPOLLIN,
                        [w = lifetime_.Weak()](std::uint32_t) {
                          if (auto* s = w.Get()) s->OnInotifyReadable();
                        })) {
    (void)inotify_fd_.Close();
    head_wd_ = reftable_wd_ = -1;
  }
}

void GitStatusWatcher::OnInotifyReadable() {
  if (!inotify_fd_ || !started_) return;
  bool refresh = false;
  alignas(struct inotify_event) std::array<char, 4096> buf{};
  for (;;) {
    const ssize_t n = ::read(inotify_fd_.Get(), buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    for (ssize_t off = 0;
         off + static_cast<ssize_t>(sizeof(struct inotify_event)) <= n;) {
      struct inotify_event ev{};
      std::memcpy(&ev, buf.data() + off, sizeof(ev));
      std::string_view name;
      if (ev.len > 0 && off + static_cast<ssize_t>(sizeof(ev) + ev.len) <= n) {
        const char* raw = buf.data() + off + sizeof(ev);
        const char* nul =
            static_cast<const char*>(std::memchr(raw, '\0', ev.len));
        name = {raw, nul ? static_cast<std::size_t>(nul - raw) : ev.len};
      }
      if ((ev.mask & IN_Q_OVERFLOW) != 0 ||
          (reftable_wd_ >= 0 && ev.wd == reftable_wd_) ||
          (head_wd_ >= 0 && ev.wd == head_wd_ &&
           (name.empty() || name == "HEAD" ||
            (ev.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0))) {
        refresh = true;
      }
      off += static_cast<ssize_t>(sizeof(ev) + ev.len);
    }
  }
  if (refresh) ScheduleRefresh();
}

void GitStatusWatcher::ScheduleRefresh() {
  if (!started_) return;
  if (fallback_proc_op_) {
    refresh_pending_ = true;
    return;
  }
  debounce_timer_.ScheduleAfter(pike::EventLoop::Milliseconds{500},
                                [w = lifetime_.Weak(), ep = epoch_]() {
                                  if (auto* s = w.Get();
                                      s && s->started_ && ep == s->epoch_) {
                                    s->RefreshNow(true);
                                  }
                                });
}

void GitStatusWatcher::RefreshNow(bool notify_on_change) {
  if (!started_ || !git_paths_) {
    return UpdateBranch(std::nullopt, notify_on_change);
  }
  auto head = InspectGitHead(*git_paths_);
  if (head.kind == GitHeadReadKind::kNeedsGitFallback) {
    return SpawnGitFallback();
  }
  UpdateBranch(head.kind == GitHeadReadKind::kResolved ? std::move(head.branch)
                                                       : std::nullopt,
               notify_on_change);
}

void GitStatusWatcher::SpawnGitFallback() {
  if (!started_ || !git_paths_) return;
  if (fallback_proc_op_) {
    refresh_pending_ = true;
    return;
  }
  pike::ProcDriver::SpawnConfig cfg{
      .max_output_bytes = 4096,
      .retain_output = true,
      .deadline = pike::EventLoop::Now() + std::chrono::seconds{5},
      .termination_grace = pike::ProcDriver::kShortHelperGrace,
      .working_directory = git_paths_->repo_dir,
  };
  auto sp = proc_driver_.Spawn(
      {"git", "--no-optional-locks", "symbolic-ref", "--quiet", "--short",
       "HEAD"},
      std::move(cfg), [](pike::ProcDriver::Stream, std::string_view) {},
      [w = lifetime_.Weak(), ep = epoch_](pike::OpId op,
                                          const pike::ProcDriver::Outcome& o) {
        auto* s = w.Get();
        if (!s || !s->started_ || ep != s->epoch_) return;
        if (s->fallback_proc_op_ == op) s->fallback_proc_op_.reset();
        std::optional<std::string> res;
        if (o.reason == pike::ProcDriver::ExitReason::kExited) {
          const auto t = o.exit_code == 0 ? pike::TrimAscii(o.stdout_data)
                                          : std::string_view{};
          res = std::string{t.empty() ? kDetachedBranch : t};
        }
        s->UpdateBranch(std::move(res), true);
        if (std::exchange(s->refresh_pending_, false) && s->started_) {
          s->ScheduleRefresh();
        }
      });
  if (sp) fallback_proc_op_ = *sp;
}

void GitStatusWatcher::UpdateBranch(std::optional<std::string> next_branch,
                                    bool notify_on_change) {
  const bool changed = branch_ != next_branch;
  branch_ = std::move(next_branch);
  if (changed && notify_on_change && on_change_) on_change_();
}

}  // namespace pike::tui
