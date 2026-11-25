#include "pike/support/WorkspaceSnapshotter.hpp"

#include "pike/support/OffloadPool.hpp"

#include <unistd.h>

#include <array>
#include <coroutine>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike {
namespace {

namespace fs = std::filesystem;

std::string TrimAsciiWhitespace(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return std::string{sv};
}

bool IsValidHexTreeSha(std::string_view sha) noexcept {
  if (sha.size() != 40 && sha.size() != 64) {
    return false;
  }
  for (const char c : sha) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                     (c >= 'A' && c <= 'F');
    if (!hex) {
      return false;
    }
  }
  return true;
}

std::string ComputeWorkspaceHashHex(std::string_view path_str) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char ch : path_str) {
    const auto b = static_cast<unsigned char>(ch);
    hash ^= static_cast<std::uint64_t>(b);
    hash *= 1099511628211ULL;
  }
  constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5',
                                         '6', '7', '8', '9', 'a', 'b',
                                         'c', 'd', 'e', 'f'};
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = kHex[hash & 0xFU];
    hash >>= 4U;
  }
  return out;
}

class ProcAwaiter {
 public:
  ProcAwaiter(ProcDriver& driver, std::vector<std::string> argv,
              ProcDriver::SpawnConfig config, CancelToken token)
      : driver_(driver),
        argv_(std::move(argv)),
        config_(std::move(config)),
        token_(std::move(token)),
        state_(std::make_shared<SharedState>()) {}

  ~ProcAwaiter() {
    cancel_reg_.Reset();
    if (state_ && state_->op != 0 && !state_->done) {
      (void)driver_.Cancel(state_->op);
    }
  }

  ProcAwaiter(const ProcAwaiter&) = delete;
  ProcAwaiter& operator=(const ProcAwaiter&) = delete;
  ProcAwaiter(ProcAwaiter&&) = delete;
  ProcAwaiter& operator=(ProcAwaiter&&) = delete;

  [[nodiscard]] bool await_ready() const noexcept {
    return token_.IsCancelled();
  }

  bool await_suspend(std::coroutine_handle<> awaiting) {
    if (token_.IsCancelled()) {
      return false;
    }
    state_->continuation = awaiting;
    auto spawned = driver_.Spawn(
        std::move(argv_), std::move(config_), nullptr,
        [state = state_](OpId, const ProcDriver::Outcome& outcome) {
          state->outcome = outcome;
          state->done = true;
          auto cont = std::exchange(state->continuation, {});
          if (cont) {
            cont.resume();
          }
        });
    if (!spawned.has_value()) {
      spawn_error_ = spawned.error();
      state_->done = true;
      return false;
    }
    state_->op = *spawned;
    if (state_->done) {
      return false;
    }
    cancel_reg_ = token_.OnCancel([driver = &driver_, state = state_]() {
      if (state->op != 0 && !state->done) {
        (void)driver->Cancel(state->op);
      }
    });
    return !state_->done;
  }

  [[nodiscard]] Result<ProcDriver::Outcome> await_resume() {
    cancel_reg_.Reset();
    if (spawn_error_.has_value()) {
      return std::unexpected(*spawn_error_);
    }
    if (token_.IsCancelled() && !state_->done) {
      return Fail(ErrorCode::kCancelled, "Git snapshot subprocess cancelled");
    }
    if (state_->outcome.reason == ProcDriver::ExitReason::kCancelled) {
      return Fail(ErrorCode::kCancelled, "Git snapshot subprocess cancelled");
    }
    if (state_->outcome.reason == ProcDriver::ExitReason::kSpawnFailed) {
      return std::unexpected(state_->outcome.SpawnError("Failed to spawn git"));
    }
    return std::move(state_->outcome);
  }

 private:
  struct SharedState {
    OpId op{0};
    bool done{false};
    ProcDriver::Outcome outcome{};
    std::coroutine_handle<> continuation{};
  };

  ProcDriver& driver_;
  std::vector<std::string> argv_;
  ProcDriver::SpawnConfig config_;
  CancelToken token_;
  std::shared_ptr<SharedState> state_;
  std::optional<Error> spawn_error_{};
  CancelToken::Registration cancel_reg_{};
};

Task<Result<ProcDriver::Outcome>> RunGit(
    EventLoop& loop, ProcDriver& driver, std::string_view cwd,
    std::optional<std::string_view> shadow_index_path,
    std::vector<std::string> git_args, CancelToken token) {
  std::vector<std::string> argv;
  argv.reserve(git_args.size() + 1);
  argv.emplace_back("git");
  for (std::string& arg : git_args) {
    argv.push_back(std::move(arg));
  }

  ProcDriver::SpawnConfig cfg{};
  cfg.max_output_bytes = std::size_t{8} * 1024U * 1024U;
  cfg.deadline = loop.Now() + EventLoop::Milliseconds{15000};
  cfg.working_directory = std::string{cwd};
  cfg.env_set.emplace_back("GIT_OPTIONAL_LOCKS", "0");
  if (shadow_index_path.has_value()) {
    cfg.env_set.emplace_back("GIT_INDEX_FILE", std::string{*shadow_index_path});
  }

  co_return co_await ProcAwaiter{driver, std::move(argv), std::move(cfg),
                                 std::move(token)};
}

constexpr std::uintmax_t kMaxUntrackedSnapshotBytes = 16ULL * 1024ULL * 1024ULL;

std::string NextShadowOpTag() {
  static std::uint64_t next_seq = 0;
  const std::uint64_t seq = ++next_seq;
  return std::to_string(static_cast<long long>(::getpid())) + "." +
         std::to_string(seq);
}

struct ScopedTempShadowIndex {
  fs::path index_path{};
  fs::path lock_path{};

  ScopedTempShadowIndex(fs::path idx, fs::path lck) noexcept
      : index_path(std::move(idx)), lock_path(std::move(lck)) {}

  ~ScopedTempShadowIndex() {
    std::error_code ec;
    if (!index_path.empty()) {
      (void)fs::remove(index_path, ec);
    }
    if (!lock_path.empty()) {
      (void)fs::remove(lock_path, ec);
    }
  }

  ScopedTempShadowIndex(const ScopedTempShadowIndex&) = delete;
  ScopedTempShadowIndex& operator=(const ScopedTempShadowIndex&) = delete;
  ScopedTempShadowIndex(ScopedTempShadowIndex&&) = delete;
  ScopedTempShadowIndex& operator=(ScopedTempShadowIndex&&) = delete;
};

void PublishBaseIndexCacheBestEffort(const fs::path& temp_index,
                                     const fs::path& shadow_dir,
                                     std::string_view op_tag) {
  std::error_code ec;
  if (!fs::is_regular_file(temp_index, ec) || ec) {
    return;
  }
  const fs::path staging =
      shadow_dir / ("index.base.tmp." + std::string{op_tag});
  const fs::path base_index = shadow_dir / "index.base";
  if (!fs::copy_file(temp_index, staging, fs::copy_options::overwrite_existing,
                     ec) ||
      ec) {
    (void)fs::remove(staging, ec);
    return;
  }
  fs::rename(staging, base_index, ec);
  if (ec) {
    (void)fs::remove(staging, ec);
  }
}

std::vector<std::string> CollectOversizedUntrackedPaths(
    const fs::path& toplevel, std::string_view nul_separated) {
  std::vector<std::string> oversized;
  std::error_code ec;
  const fs::path norm_top = toplevel.lexically_normal();
  std::size_t pos = 0;
  while (pos < nul_separated.size()) {
    const std::size_t nul = nul_separated.find('\0', pos);
    const std::string_view rel = nul == std::string_view::npos
                                     ? nul_separated.substr(pos)
                                     : nul_separated.substr(pos, nul - pos);
    pos = nul == std::string_view::npos ? nul_separated.size() : nul + 1;
    if (rel.empty()) {
      continue;
    }
    const fs::path candidate = (norm_top / fs::path{rel}).lexically_normal();
    const fs::file_status st = fs::symlink_status(candidate, ec);
    if (ec || st.type() != fs::file_type::regular) {
      ec.clear();
      continue;
    }
    const std::uintmax_t sz = fs::file_size(candidate, ec);
    if (!ec && sz > kMaxUntrackedSnapshotBytes) {
      oversized.emplace_back(rel);
    }
    ec.clear();
  }
  return oversized;
}

bool IsSubpathWithinRoot(const fs::path& candidate, const fs::path& root) {
  const std::string cand_s = candidate.lexically_normal().generic_string();
  const std::string root_s = root.lexically_normal().generic_string();
  return cand_s.size() > root_s.size() && cand_s.starts_with(root_s) &&
         cand_s[root_s.size()] == '/';
}

void RemoveUntrackedFilesFromNullList(const fs::path& toplevel,
                                      std::string_view nul_separated) {
  std::error_code ec;
  const fs::path norm_top = toplevel.lexically_normal();
  std::size_t pos = 0;
  while (pos < nul_separated.size()) {
    const std::size_t nul = nul_separated.find('\0', pos);
    const std::string_view rel = nul == std::string_view::npos
                                     ? nul_separated.substr(pos)
                                     : nul_separated.substr(pos, nul - pos);
    pos = nul == std::string_view::npos ? nul_separated.size() : nul + 1;
    if (rel.empty()) {
      continue;
    }
    const fs::path target = (norm_top / fs::path{rel}).lexically_normal();
    if (!IsSubpathWithinRoot(target, norm_top)) {
      continue;
    }
    // Never delete oversized (>16 MiB) regular files that CaptureTree
    // intentionally excluded from the snapshot index.
    const fs::file_status st = fs::symlink_status(target, ec);
    if (!ec && st.type() == fs::file_type::regular) {
      const std::uintmax_t sz = fs::file_size(target, ec);
      if (!ec && sz > kMaxUntrackedSnapshotBytes) {
        continue;
      }
    }
    ec.clear();

    (void)fs::remove_all(target, ec);
    fs::path parent = target.parent_path();
    while (IsSubpathWithinRoot(parent, norm_top)) {
      if (!fs::is_empty(parent, ec) || ec) {
        break;
      }
      if (!fs::remove(parent, ec) || ec) {
        break;
      }
      parent = parent.parent_path();
    }
  }
}

}  // namespace

WorkspaceSnapshotter::WorkspaceSnapshotter(EventLoop& loop,
                                           ProcDriver& proc_driver,
                                           std::string workspace_root,
                                           std::string snapshots_dir,
                                           OffloadPool* offload_pool)
    : loop_(loop),
      proc_driver_(proc_driver),
      workspace_root_(std::move(workspace_root)),
      snapshots_dir_(std::move(snapshots_dir)),
      offload_pool_(offload_pool) {}

Task<Result<std::optional<std::string>>> WorkspaceSnapshotter::CaptureTree(
    CancelToken cancel_token) {
  if (workspace_root_.empty() || snapshots_dir_.empty()) {
    co_return std::optional<std::string>{std::nullopt};
  }
  std::error_code ec;
  if (!fs::is_directory(fs::path{workspace_root_}, ec) || ec) {
    co_return std::optional<std::string>{std::nullopt};
  }

  auto top_res =
      co_await RunGit(loop_, proc_driver_, workspace_root_, std::nullopt,
                      {"rev-parse", "--show-toplevel"}, cancel_token);
  if (!top_res.has_value()) {
    if (top_res.error().code == ErrorCode::kCancelled) {
      co_return std::unexpected(top_res.error());
    }
    co_return std::optional<std::string>{std::nullopt};
  }
  if (top_res->reason != ProcDriver::ExitReason::kExited ||
      top_res->exit_code != 0) {
    co_return std::optional<std::string>{std::nullopt};
  }

  const std::string toplevel = TrimAsciiWhitespace(top_res->stdout_data);
  if (toplevel.empty()) {
    co_return std::optional<std::string>{std::nullopt};
  }

  const fs::path shadow_dir =
      fs::path{snapshots_dir_} / ComputeWorkspaceHashHex(toplevel);
  (void)fs::create_directories(shadow_dir, ec);
  if (ec) {
    co_return Fail(ErrorCode::kIoError,
                   "Failed to create snapshot shadow directory '" +
                       shadow_dir.string() + "': " + ec.message());
  }

  const std::string op_tag = NextShadowOpTag();
  const fs::path temp_index = shadow_dir / ("index." + op_tag);
  const fs::path temp_lock = shadow_dir / ("index." + op_tag + ".lock");
  ScopedTempShadowIndex temp_guard{temp_index, temp_lock};

  // Detect untracked non-ignored files > 16 MiB against the real repository
  // index (read-only with GIT_OPTIONAL_LOCKS=0) so huge build artifacts never
  // bloat .git/objects.
  std::vector<std::string> oversized_untracked;
  auto untracked_res = co_await RunGit(
      loop_, proc_driver_, toplevel, std::nullopt,
      {"ls-files", "--others", "--exclude-standard", "-z"}, cancel_token);
  if (!untracked_res.has_value()) {
    co_return std::unexpected(untracked_res.error());
  }
  if (untracked_res->reason == ProcDriver::ExitReason::kExited &&
      untracked_res->exit_code == 0 && !untracked_res->stdout_data.empty()) {
    if (offload_pool_ != nullptr) {
      std::string nul_list = std::move(untracked_res->stdout_data);
      PIKE_CO_ASSIGN_OR_RETURN(
          oversized_untracked,
          co_await offload_pool_->Run(
              [toplevel, list = std::move(
                             nul_list)]() -> Result<std::vector<std::string>> {
                return CollectOversizedUntrackedPaths(fs::path{toplevel}, list);
              },
              cancel_token));
    } else {
      oversized_untracked = CollectOversizedUntrackedPaths(
          fs::path{toplevel}, untracked_res->stdout_data);
    }
  }

  const fs::path base_index = shadow_dir / "index.base";
  bool seeded = false;
  if (oversized_untracked.empty() && fs::is_regular_file(base_index, ec) &&
      !ec) {
    seeded = fs::copy_file(base_index, temp_index,
                           fs::copy_options::overwrite_existing, ec) &&
             !ec;
    ec.clear();
  }
  if (!seeded) {
    // Seed from HEAD if the repository has at least one commit; ignore failure
    // on unborn branches so `git add -A` initializes a fresh shadow index.
    (void)co_await RunGit(loop_, proc_driver_, toplevel, temp_index.string(),
                          {"read-tree", "HEAD"}, cancel_token);
  }

  std::vector<std::string> add_args{"add", "-A", "--", "."};
  for (const std::string& rel : oversized_untracked) {
    add_args.push_back(":(top,literal,exclude)" + rel);
  }

  auto add_res =
      co_await RunGit(loop_, proc_driver_, toplevel, temp_index.string(),
                      std::move(add_args), cancel_token);
  if (!add_res.has_value()) {
    co_return std::unexpected(add_res.error());
  }
  if (add_res->reason != ProcDriver::ExitReason::kExited ||
      add_res->exit_code != 0) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "git add -A on shadow index failed: " +
                       TrimAsciiWhitespace(add_res->stderr_data));
  }

  auto tree_res =
      co_await RunGit(loop_, proc_driver_, toplevel, temp_index.string(),
                      {"write-tree"}, cancel_token);
  if (!tree_res.has_value()) {
    co_return std::unexpected(tree_res.error());
  }
  if (tree_res->reason != ProcDriver::ExitReason::kExited ||
      tree_res->exit_code != 0) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "git write-tree on shadow index failed: " +
                       TrimAsciiWhitespace(tree_res->stderr_data));
  }

  const std::string tree_sha = TrimAsciiWhitespace(tree_res->stdout_data);
  if (!IsValidHexTreeSha(tree_sha)) {
    co_return Fail(
        ErrorCode::kParseError,
        "git write-tree returned invalid tree SHA: '" + tree_sha + "'");
  }

  // Pin captured tree under refs/pike/snapshots/<tree_sha> (with
  // GIT_OPTIONAL_LOCKS=0 set by RunGit) so `git gc` never prunes active
  // checkpoints.
  auto pin_res = co_await RunGit(
      loop_, proc_driver_, toplevel, std::nullopt,
      {"update-ref", "refs/pike/snapshots/" + tree_sha, tree_sha},
      cancel_token);
  if (!pin_res.has_value()) {
    co_return std::unexpected(pin_res.error());
  }
  if (pin_res->reason != ProcDriver::ExitReason::kExited ||
      pin_res->exit_code != 0) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "git update-ref for snapshot failed: " +
                       TrimAsciiWhitespace(pin_res->stderr_data));
  }

  PublishBaseIndexCacheBestEffort(temp_index, shadow_dir, op_tag);
  co_return std::optional<std::string>{tree_sha};
}

Task<Status> WorkspaceSnapshotter::RestoreTree(std::string_view tree_sha,
                                               CancelToken cancel_token) {
  const std::string clean_sha = TrimAsciiWhitespace(tree_sha);
  if (!IsValidHexTreeSha(clean_sha)) {
    co_return Fail(ErrorCode::kInvalidArgument,
                   "Invalid snapshot tree SHA '" + clean_sha + "'");
  }
  if (workspace_root_.empty() || snapshots_dir_.empty()) {
    co_return Fail(ErrorCode::kInvalidArgument,
                   "WorkspaceSnapshotter requires non-empty workspace_root and "
                   "snapshots_dir");
  }

  auto top_res =
      co_await RunGit(loop_, proc_driver_, workspace_root_, std::nullopt,
                      {"rev-parse", "--show-toplevel"}, cancel_token);
  if (!top_res.has_value()) {
    co_return std::unexpected(top_res.error());
  }
  if (top_res->reason != ProcDriver::ExitReason::kExited ||
      top_res->exit_code != 0) {
    co_return Fail(
        ErrorCode::kInvalidArgument,
        "Workspace '" + workspace_root_ + "' is not inside a Git worktree");
  }
  const std::string toplevel = TrimAsciiWhitespace(top_res->stdout_data);

  std::error_code ec;
  const fs::path shadow_dir =
      fs::path{snapshots_dir_} / ComputeWorkspaceHashHex(toplevel);
  (void)fs::create_directories(shadow_dir, ec);
  if (ec) {
    co_return Fail(ErrorCode::kIoError,
                   "Failed to create snapshot shadow directory '" +
                       shadow_dir.string() + "': " + ec.message());
  }

  const std::string op_tag = NextShadowOpTag();
  const fs::path temp_index = shadow_dir / ("index." + op_tag);
  const fs::path temp_lock = shadow_dir / ("index." + op_tag + ".lock");
  ScopedTempShadowIndex temp_guard{temp_index, temp_lock};

  auto read_res =
      co_await RunGit(loop_, proc_driver_, toplevel, temp_index.string(),
                      {"read-tree", clean_sha}, cancel_token);
  if (!read_res.has_value()) {
    co_return std::unexpected(read_res.error());
  }
  if (read_res->reason != ProcDriver::ExitReason::kExited ||
      read_res->exit_code != 0) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "git read-tree failed for '" + clean_sha +
                       "': " + TrimAsciiWhitespace(read_res->stderr_data));
  }

  auto others_res = co_await RunGit(
      loop_, proc_driver_, toplevel, temp_index.string(),
      {"ls-files", "--others", "--exclude-standard", "-z"}, cancel_token);
  if (!others_res.has_value()) {
    co_return std::unexpected(others_res.error());
  }
  if (others_res->reason == ProcDriver::ExitReason::kExited &&
      others_res->exit_code == 0 && !others_res->stdout_data.empty()) {
    if (offload_pool_ != nullptr) {
      std::string nul_list = std::move(others_res->stdout_data);
      PIKE_CO_TRY(co_await offload_pool_->Run(
          [toplevel, list = std::move(nul_list)]() -> Status {
            RemoveUntrackedFilesFromNullList(fs::path{toplevel}, list);
            return Ok();
          },
          cancel_token));
    } else {
      RemoveUntrackedFilesFromNullList(fs::path{toplevel},
                                       others_res->stdout_data);
    }
  }

  auto checkout_res =
      co_await RunGit(loop_, proc_driver_, toplevel, temp_index.string(),
                      {"checkout-index", "-a", "-f"}, cancel_token);
  if (!checkout_res.has_value()) {
    co_return std::unexpected(checkout_res.error());
  }
  if (checkout_res->reason != ProcDriver::ExitReason::kExited ||
      checkout_res->exit_code != 0) {
    co_return Fail(ErrorCode::kSubprocessFailed,
                   "git checkout-index failed: " +
                       TrimAsciiWhitespace(checkout_res->stderr_data));
  }

  PublishBaseIndexCacheBestEffort(temp_index, shadow_dir, op_tag);
  co_return Ok();
}

}  // namespace pike
