#include "BuiltinFileTools.hpp"

#include "BuiltinSearchTools.hpp"
#include "OutputSpillover.hpp"
#include "UnifiedDiff.hpp"
#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/ImageUtils.hpp"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::detail {

namespace {

constexpr std::size_t kStreamChunkBytes = std::size_t{64} * 1024;

struct UniqueFd {
  int fd{-1};
  UniqueFd() = default;
  explicit UniqueFd(int f) noexcept : fd(f) {}
  ~UniqueFd() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;
  UniqueFd(UniqueFd&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
      if (fd >= 0) {
        ::close(fd);
      }
      fd = std::exchange(other.fd, -1);
    }
    return *this;
  }
  int Release() noexcept { return std::exchange(fd, -1); }
};

FileIdentity IdentityOf(const struct stat& st) noexcept {
  return FileIdentity{.device = st.st_dev, .inode = st.st_ino};
}

bool MatchesIdentity(const struct stat& st,
                     const FileIdentity& identity) noexcept {
  return st.st_dev == identity.device && st.st_ino == identity.inode;
}

pike::Error TargetChanged(std::string_view action, std::string_view path) {
  return pike::MakeError(
      pike::ErrorCode::kInvalidArgument,
      "cannot " + std::string{action} + " '" + std::string{path} +
          "': target changed after authorization (possible symlink swap)");
}

struct OpenedRegularFile {
  UniqueFd fd{};
  std::uint64_t stat_size{0};
  FileIdentity identity{};
};

pike::Result<OpenedRegularFile> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    if (expected_identity.has_value()) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(st, *expected_identity)) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int raw_fd =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (raw_fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  UniqueFd fd{raw_fd};
  struct stat opened{};
  if (::fstat(fd.fd, &opened) != 0) {
    const int saved = errno;
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (!MatchesIdentity(opened, IdentityOf(st))) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(opened, *expected_identity)) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int flags = ::fcntl(fd.fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd.fd, F_SETFL, flags & ~O_NONBLOCK);
  }
  return OpenedRegularFile{
      .fd = std::move(fd),
      .stat_size = opened.st_size > 0
                       ? static_cast<std::uint64_t>(opened.st_size)
                       : std::uint64_t{0},
      .identity = IdentityOf(opened),
  };
}

pike::Result<ssize_t> ReadChunkRetryIntr(int fd, char* buf, std::size_t len,
                                         std::string_view display_path) {
  for (;;) {
    const ssize_t n = ::read(fd, buf, len);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + std::string{display_path} +
                            "': " + std::strerror(errno));
    }
    return n;
  }
}

struct FileSnapshot {
  std::string data{};
  FileIdentity identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
  PIKE_ASSIGN_OR_RETURN(OpenedRegularFile opened,
                        OpenRegularFile(path, path, expected_identity));
  std::string data;
  char buffer[16384];
  bool truncated = false;
  for (;;) {
    PIKE_ASSIGN_OR_RETURN(
        const ssize_t n,
        ReadChunkRetryIntr(opened.fd.fd, buffer, sizeof(buffer), path));
    if (n == 0) {
      break;
    }
    const std::size_t room = max_bytes - std::min(max_bytes, data.size());
    const std::size_t take = std::min(room, static_cast<std::size_t>(n));
    data.append(buffer, take);
    if (take < static_cast<std::size_t>(n)) {
      truncated = true;
      break;
    }
  }
  if (truncated) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "file '" + path + "' exceeds the readable size limit");
  }
  return FileSnapshot{.data = std::move(data), .identity = opened.identity};
}

std::string TruncateUtf8Prefix(std::string_view str, std::size_t max_bytes) {
  if (str.size() <= max_bytes) {
    return std::string{str};
  }
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(str[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  return std::string{str.substr(0, cut)};
}

ToolOutcome FormatImageReadOutcome(const ToolCallRequest& request,
                                   const std::string& data,
                                   std::string_view mime) {
  const auto bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
  const auto dims = pike::ParseImageDimensions(bytes, mime);
  const std::string b64 = pike::Base64Encode(bytes);
  const std::string note =
      pike::FormatImageReadNote(mime, dims, data.size(), true);

  ToolOutcome outcome = OkOutcome(request, note);
  outcome.content_blocks.push_back(pike::ai::TextBlock{.text = note});
  outcome.content_blocks.push_back(
      pike::ai::ImageBlock{.data = b64, .mime_type = std::string{mime}});

  std::string structured = "{\"type\":\"image\",\"data\":";
  AppendJsonEscaped(structured, b64);
  structured += ",\"mimeType\":";
  AppendJsonEscaped(structured, mime);
  structured += ",\"note\":";
  AppendJsonEscaped(structured, note);
  structured.push_back('}');
  outcome.structured_json = std::move(structured);
  return outcome;
}

ToolOutcome FormatTextReadOutcome(const ToolCallRequest& request,
                                  std::string selected) {
  std::string structured;
  AppendJsonEscaped(structured, selected);
  ToolOutcome outcome = OkOutcome(request, std::move(selected));
  outcome.structured_json = std::move(structured);
  return outcome;
}

struct TextLineStreamState {
  std::uint64_t start_line{1};
  std::uint64_t requested_limit{0};
  std::uint64_t capped_line_limit{0};
  bool caller_capped_below_default{false};

  std::uint64_t current_line{1};
  std::uint64_t emitted_lines{0};
  std::uint64_t last_emitted_line{1};
  std::string selected{};
  std::string current_line_buf{};
  bool current_line_overflowed{false};
  bool truncated_by_cap{false};
  bool check_more_after_line_cap{false};
  bool stop_scanning{false};

  void AppendLineSegment(std::string_view seg) {
    if (current_line_overflowed) {
      return;
    }
    if (current_line_buf.size() + seg.size() <= kDefaultMaxBytes + 4) {
      current_line_buf.append(seg);
      return;
    }
    const std::size_t room =
        (kDefaultMaxBytes + 4) > current_line_buf.size()
            ? ((kDefaultMaxBytes + 4) - current_line_buf.size())
            : std::size_t{0};
    current_line_buf.append(seg.substr(0, room));
    current_line_overflowed = true;
  }

  void FlushCompletedLine(bool has_newline) {
    const std::size_t nl_bytes = has_newline ? 1U : 0U;
    if (current_line_overflowed ||
        selected.size() + current_line_buf.size() + nl_bytes >
            kDefaultMaxBytes) {
      truncated_by_cap = true;
      if (emitted_lines == 0) {
        selected = TruncateUtf8Prefix(current_line_buf, kDefaultMaxBytes);
        last_emitted_line = current_line;
      }
      stop_scanning = true;
      return;
    }
    selected.append(current_line_buf);
    if (has_newline) {
      selected.push_back('\n');
    }
    current_line_buf.clear();
    ++emitted_lines;
    last_emitted_line = current_line;
    if (emitted_lines >= capped_line_limit) {
      if (caller_capped_below_default && emitted_lines >= requested_limit) {
        stop_scanning = true;
      } else {
        check_more_after_line_cap = true;
      }
    }
  }

  void ProcessChunk(std::string_view chunk) {
    std::size_t pos = 0;
    while (pos < chunk.size() && !stop_scanning) {
      if (check_more_after_line_cap) {
        truncated_by_cap = true;
        stop_scanning = true;
        return;
      }
      const void* nl_ptr =
          std::memchr(chunk.data() + pos, '\n', chunk.size() - pos);
      if (current_line < start_line) {
        if (nl_ptr == nullptr) {
          return;
        }
        pos = static_cast<std::size_t>(static_cast<const char*>(nl_ptr) -
                                       chunk.data()) +
              1;
        ++current_line;
        continue;
      }
      const std::size_t seg_end =
          nl_ptr == nullptr
              ? chunk.size()
              : static_cast<std::size_t>(static_cast<const char*>(nl_ptr) -
                                         chunk.data());
      AppendLineSegment(chunk.substr(pos, seg_end - pos));
      if (nl_ptr == nullptr) {
        if (current_line_overflowed) {
          FlushCompletedLine(false);
        }
        return;
      }
      pos = seg_end + 1;
      FlushCompletedLine(true);
      ++current_line;
    }
  }
};

pike::Result<std::string> StreamSelectTextLines(OpenedRegularFile& opened,
                                                std::string_view initial_chunk,
                                                const ReadArgs& args,
                                                std::size_t max_read_bytes) {
  const std::uint64_t start_line =
      std::max<std::uint64_t>(1, args.offset.value_or(1));
  const std::uint64_t requested_limit =
      args.limit.value_or(std::numeric_limits<std::uint64_t>::max());
  TextLineStreamState st{
      .start_line = start_line,
      .requested_limit = requested_limit,
      .capped_line_limit =
          std::min<std::uint64_t>(requested_limit, kDefaultMaxLines),
      .caller_capped_below_default =
          args.limit.has_value() && *args.limit <= kDefaultMaxLines,
      .last_emitted_line = start_line,
  };

  std::uint64_t total_bytes_read = initial_chunk.size();
  bool seen_nul =
      std::memchr(initial_chunk.data(), '\0', initial_chunk.size()) != nullptr;
  const bool over_initial =
      opened.stat_size > max_read_bytes || total_bytes_read > max_read_bytes;
  if (seen_nul && over_initial) {
    return pike::Fail(
        pike::ErrorCode::kToolExecutionFailed,
        "file '" + args.path + "' exceeds the readable size limit");
  }

  st.ProcessChunk(initial_chunk);

  std::vector<char> buf(kStreamChunkBytes);
  while (!st.stop_scanning) {
    PIKE_ASSIGN_OR_RETURN(
        const ssize_t n,
        ReadChunkRetryIntr(opened.fd.fd, buf.data(), buf.size(), args.path));
    if (n == 0) {
      break;
    }
    const std::string_view chunk{buf.data(), static_cast<std::size_t>(n)};
    total_bytes_read += chunk.size();
    if (!seen_nul) {
      seen_nul = std::memchr(chunk.data(), '\0', chunk.size()) != nullptr;
    }
    if (seen_nul && (opened.stat_size > max_read_bytes ||
                     total_bytes_read > max_read_bytes)) {
      return pike::Fail(
          pike::ErrorCode::kToolExecutionFailed,
          "file '" + args.path + "' exceeds the readable size limit");
    }
    st.ProcessChunk(chunk);
  }

  if (!st.stop_scanning && st.current_line >= st.start_line &&
      (!st.current_line_buf.empty() || st.current_line_overflowed)) {
    st.FlushCompletedLine(false);
  }

  if (st.truncated_by_cap) {
    if (!st.selected.empty() && st.selected.back() != '\n') {
      st.selected.push_back('\n');
    }
    st.selected += "[Truncated at line " +
                   std::to_string(st.last_emitted_line) +
                   "; pass offset=" + std::to_string(st.last_emitted_line + 1) +
                   " to read more]";
  }
  return std::move(st.selected);
}

std::pair<std::string, std::string> SplitDirAndFilename(
    const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    return {".", path};
  }
  if (slash == 0) {
    return {"/", path.substr(1)};
  }
  return {path.substr(0, slash), path.substr(slash + 1)};
}

pike::Status WriteWholeFile(const std::string& path, std::string_view content,
                            mode_t default_mode,
                            std::optional<FileIdentity> expected_identity) {
  struct stat before{};
  bool found_regular = false;
  FileIdentity before_identity{};
  mode_t effective_mode = default_mode;

  if (::lstat(path.c_str(), &before) == 0) {
    if (!S_ISREG(before.st_mode)) {
      if (expected_identity.has_value()) {
        return std::unexpected(TargetChanged("write", path));
      }
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    found_regular = true;
    before_identity = IdentityOf(before);
    effective_mode = before.st_mode & 07777;
    if (expected_identity.has_value() &&
        !(before_identity == *expected_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }
  if (expected_identity.has_value() && !found_regular) {
    return std::unexpected(TargetChanged("write", path));
  }

  const auto [parent_dir, base_name] = SplitDirAndFilename(path);
  std::string tmp_template =
      (parent_dir == "/" ? std::string{"/"} : (parent_dir + "/")) +
      ".pike-tmp-" + base_name + ".XXXXXX";
  const int tmp_fd = ::mkostemp(tmp_template.data(), O_CLOEXEC);
  if (tmp_fd < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temporary file for '" + path +
                          "': " + std::strerror(errno));
  }

  auto cleanup_tmp = [&]() noexcept { (void)::unlink(tmp_template.c_str()); };

  if (found_regular) {
    (void)::fchmod(tmp_fd, effective_mode);
  } else {
    const mode_t cur_umask = ::umask(0);
    ::umask(cur_umask);
    (void)::fchmod(tmp_fd, default_mode & ~cur_umask);
  }

  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(tmp_fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(tmp_fd);
      cleanup_tmp();
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot write '" + path + "': " + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }

  if (::fsync(tmp_fd) != 0 && errno != EINVAL && errno != EROFS) {
    const int saved = errno;
    ::close(tmp_fd);
    cleanup_tmp();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot fsync '" + path + "': " + std::strerror(saved));
  }
  if (::close(tmp_fd) != 0) {
    const int saved = errno;
    cleanup_tmp();
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(saved));
  }

  struct stat pre_rename{};
  if (::lstat(path.c_str(), &pre_rename) == 0) {
    if (!found_regular) {
      cleanup_tmp();
      if (!S_ISREG(pre_rename.st_mode) && !S_ISLNK(pre_rename.st_mode)) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "cannot write '" + path + "': not a regular file");
      }
      return std::unexpected(TargetChanged("write", path));
    }
    if (!S_ISREG(pre_rename.st_mode) ||
        !MatchesIdentity(pre_rename, before_identity)) {
      cleanup_tmp();
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT || found_regular) {
    const int saved = errno;
    cleanup_tmp();
    if (found_regular) {
      return std::unexpected(TargetChanged("write", path));
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(saved));
  }

  if (::rename(tmp_template.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    cleanup_tmp();
    if (saved == EISDIR || saved == ENOTDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot commit '" + path + "': " + std::strerror(saved));
  }
  return pike::Ok();
}

pike::Status CreateParentDirs(const std::string& path) {
  const std::size_t last_slash = path.find_last_of('/');
  if (last_slash == std::string::npos || last_slash == 0) {
    return pike::Ok();
  }
  const std::string prefix = path.substr(0, last_slash);
  for (std::size_t i = 1; i < prefix.size(); ++i) {
    if (prefix[i] != '/') {
      continue;
    }
    const std::string partial = prefix.substr(0, i);
    if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "cannot create directory '" + partial + "': " + std::strerror(errno));
    }
  }
  if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot create directory '" + prefix + "': " + std::strerror(errno));
  }
  return pike::Ok();
}

struct OffloadedReadItemResult {
  ToolOutcome outcome{};
  std::optional<pike::code_intel::SymbolCache> updated_cache{};
};

struct ReadGroupState : std::enable_shared_from_this<ReadGroupState> {
  pike::EventLoop& loop;
  pike::ProcDriver& procs;
  const ToolPipeline::Config& config;
  pike::code_intel::SymbolCache& symbol_cache;
  std::vector<ToolOutcome>& outcomes;
  std::move_only_function<void()> on_done{};
  pike::LinuxSandboxSpec effective_sandbox{};
  pike::CancelSource cancel_source{};
  std::vector<std::move_only_function<void()>> item_cancels{};
  std::size_t remaining{0};
  bool finished{false};
  std::string session_id{};

  ReadGroupState(pike::EventLoop& loop_ref, pike::ProcDriver& procs_ref,
                 const ToolPipeline::Config& cfg,
                 pike::code_intel::SymbolCache& cache_ref, std::string sid,
                 std::vector<ToolOutcome>& outcomes_ref,
                 std::move_only_function<void()> done_cb)
      : loop(loop_ref),
        procs(procs_ref),
        config(cfg),
        symbol_cache(cache_ref),
        outcomes(outcomes_ref),
        on_done(std::move(done_cb)),
        effective_sandbox(BuildEffectiveToolSandboxSpec(
            cfg.sandbox, cfg.workspace_root, cfg.artifacts_dir)),
        session_id(std::move(sid)) {}

  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase) const {
    if (config.observer) {
      config.observer(request, phase);
    }
  }

  void MaybeFinishGroup() {
    if (finished || remaining != 0) {
      return;
    }
    finished = true;
    item_cancels.clear();
    auto cb = std::move(on_done);
    if (cb) {
      cb();
    }
  }

  void CompleteOne() {
    if (remaining > 0) {
      --remaining;
    }
    MaybeFinishGroup();
  }

  void CancelAll() {
    if (finished) {
      return;
    }
    finished = true;
    cancel_source.Cancel();
    for (auto& cancel_fn : item_cancels) {
      if (cancel_fn) {
        auto fn = std::move(cancel_fn);
        fn();
      }
    }
    item_cancels.clear();
    remaining = 0;
    auto cb = std::move(on_done);
    if (cb) {
      cb();
    }
  }
};

pike::Task<void> RunOffloadedReadGroupItem(
    std::shared_ptr<ReadGroupState> state, std::size_t index,
    ToolCallRequest request, std::shared_ptr<bool> done_flag,
    pike::OffloadPool* pool, pike::CancelToken token,
    std::move_only_function<pike::Result<OffloadedReadItemResult>()> work) {
  pike::Result<OffloadedReadItemResult> res =
      co_await pool->Run(std::move(work), token);
  if (*done_flag || state->finished) {
    co_return;
  }
  *done_flag = true;
  if (!res.has_value()) {
    state->outcomes[index] = FailOutcome(
        request,
        res.error().code == pike::ErrorCode::kCancelled
            ? pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted")
            : res.error());
  } else {
    if (res->updated_cache.has_value()) {
      state->symbol_cache.MergeFrom(*res->updated_cache);
    }
    state->outcomes[index] = std::move(res->outcome);
  }
  state->Notify(request, ToolPipeline::ExecutionPhase::kFinished);
  state->CompleteOne();
}

void StartOffloadedReadItem(
    pike::EventLoop& loop, std::shared_ptr<ReadGroupState>& state,
    std::size_t index, const ToolCallRequest& request,
    std::move_only_function<pike::Result<OffloadedReadItemResult>()> work) {
  state->Notify(request, ToolPipeline::ExecutionPhase::kStarted);
  auto done_flag = std::make_shared<bool>(false);
  auto task_op = std::make_shared<pike::AsyncOp>(pike::StartTask(
      loop, RunOffloadedReadGroupItem(
                state, index, request, done_flag, state->config.offload_pool,
                state->cancel_source.Token(), std::move(work))));
  if (!*done_flag) {
    std::weak_ptr<ReadGroupState> weak_state = state;
    state->item_cancels.push_back([weak_state = std::move(weak_state), index,
                                   req = request, done_flag,
                                   task_op]() mutable {
      if (*done_flag) {
        return;
      }
      *done_flag = true;
      task_op->Cancel();
      if (auto locked = weak_state.lock()) {
        locked->outcomes[index] = FailOutcome(
            req,
            pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
        locked->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
      }
    });
  }
}

template <typename StartFn>
void StartReadGroupSearchCall(std::shared_ptr<ReadGroupState>& state,
                              std::size_t index, const ValidatedCall& call,
                              bool spill_output, StartFn&& start_fn) {
  state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
  auto done_flag = std::make_shared<bool>(false);
  pike::AsyncOp op = std::forward<StartFn>(
      start_fn)([state, index, req = call.request, spill_output,
                 done_flag](pike::Result<std::string> res) {
    if (*done_flag || state->finished) {
      return;
    }
    *done_flag = true;
    ToolOutcome out = res.has_value()
                          ? OkOutcome(req, std::move(*res))
                          : FailOutcome(req, std::move(res.error()));
    if (out.success && spill_output) {
      MaybeSpillToolOutput(out, out.content, state->config, state->session_id);
    }
    state->outcomes[index] = std::move(out);
    state->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
  });
  if (!*done_flag) {
    std::weak_ptr<ReadGroupState> weak_state = state;
    state->item_cancels.push_back([weak_state = std::move(weak_state), index,
                                   req = call.request, done_flag,
                                   cancel = std::move(op.cancel)]() mutable {
      if (*done_flag) {
        return;
      }
      *done_flag = true;
      if (cancel) {
        cancel();
      }
      if (auto locked = weak_state.lock()) {
        locked->outcomes[index] = FailOutcome(
            req,
            pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
        locked->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
      }
    });
  }
}

void StartReadGroupEntry(pike::EventLoop& loop, pike::ProcDriver& procs,
                         std::shared_ptr<ReadGroupState>& state,
                         std::size_t index, const ValidatedCall& call,
                         std::vector<ToolOutcome>& outcomes) {
  pike::OffloadPool* pool = state->config.offload_pool;
  const pike::LinuxSandboxSpec* sandbox_ptr =
      state->effective_sandbox.enabled ? &state->effective_sandbox : nullptr;

  if (call.spec->kind == ToolKind::kRead) {
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    if (pool != nullptr) {
      ToolCallRequest req_copy = call.request;
      ReadArgs args_copy = args;
      std::string resolved_copy = call.resolved_path;
      const std::size_t max_bytes = state->config.max_read_bytes;
      const std::optional<FileIdentity> auth_id = call.authorized_identity;
      StartOffloadedReadItem(
          loop, state, index, call.request,
          [req_copy = std::move(req_copy), args_copy = std::move(args_copy),
           resolved_copy = std::move(resolved_copy), max_bytes,
           auth_id]() -> pike::Result<OffloadedReadItemResult> {
            return OffloadedReadItemResult{
                .outcome = ExecuteRead(req_copy, args_copy, resolved_copy,
                                       max_bytes, auth_id)};
          });
      return;
    }
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    outcomes[index] =
        ExecuteRead(call.request, args, call.resolved_path,
                    state->config.max_read_bytes, call.authorized_identity);
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }

  if (call.spec->kind == ToolKind::kLs) {
    const auto& args = std::get<LsParams>(call.args);
    if (pool != nullptr) {
      ToolCallRequest req_copy = call.request;
      std::string resolved_copy = call.resolved_path;
      const std::uint64_t lim = args.limit;
      StartOffloadedReadItem(
          loop, state, index, call.request,
          [req_copy = std::move(req_copy),
           resolved_copy = std::move(resolved_copy),
           lim]() -> pike::Result<OffloadedReadItemResult> {
            auto res = ExecuteLs(resolved_copy, lim);
            ToolOutcome out =
                res.has_value() ? OkOutcome(req_copy, std::move(*res))
                                : FailOutcome(req_copy, std::move(res.error()));
            return OffloadedReadItemResult{.outcome = std::move(out)};
          });
      return;
    }
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    auto res = ExecuteLs(call.resolved_path, args.limit);
    outcomes[index] = res.has_value()
                          ? OkOutcome(call.request, std::move(*res))
                          : FailOutcome(call.request, std::move(res.error()));
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }

  if (call.spec->kind == ToolKind::kSessionSearch) {
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    const auto& args = std::get<SessionSearchArgs>(call.args);
    if (!state->config.session_search_handler) {
      outcomes[index] = OkOutcome(call.request, "No session store configured.");
    } else {
      auto res = state->config.session_search_handler(SessionSearchQuery{
          .query = args.query,
          .all_workspaces = args.all_workspaces,
          .limit = static_cast<std::size_t>(args.limit),
      });
      outcomes[index] = res.has_value()
                            ? OkOutcome(call.request, std::move(*res))
                            : FailOutcome(call.request, std::move(res.error()));
    }
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }

  if (call.spec->kind == ToolKind::kGrep) {
    const auto& args = std::get<GrepParams>(call.args);
    StartReadGroupSearchCall(state, index, call, true, [&](auto cb) {
      return StartGrep(loop, procs, args, call.resolved_path, std::move(cb),
                       pool, sandbox_ptr);
    });
    return;
  }

  if (call.spec->kind == ToolKind::kFind) {
    const auto& args = std::get<FindParams>(call.args);
    StartReadGroupSearchCall(state, index, call, false, [&](auto cb) {
      return StartFind(loop, procs, args, call.resolved_path, std::move(cb),
                       pool, sandbox_ptr);
    });
    return;
  }

  if (call.spec->kind == ToolKind::kRepoOutline) {
    const auto& args = std::get<RepoOutlineArgs>(call.args);
    if (pool != nullptr) {
      ToolCallRequest req_copy = call.request;
      RepoOutlineArgs args_copy = args;
      std::string resolved_copy = call.resolved_path;
      pike::code_intel::SymbolCache cache_snapshot = state->symbol_cache;
      StartOffloadedReadItem(
          loop, state, index, call.request,
          [req_copy = std::move(req_copy), args_copy = std::move(args_copy),
           resolved_copy = std::move(resolved_copy),
           cache_snapshot = std::move(cache_snapshot)]() mutable
              -> pike::Result<OffloadedReadItemResult> {
            ToolOutcome out = ExecuteRepoOutline(
                req_copy, args_copy, resolved_copy, &cache_snapshot);
            return OffloadedReadItemResult{
                .outcome = std::move(out),
                .updated_cache = std::move(cache_snapshot)};
          });
      return;
    }
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    outcomes[index] = ExecuteRepoOutline(call.request, args, call.resolved_path,
                                         &state->symbol_cache);
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }

  if (call.spec->kind == ToolKind::kReadSymbol) {
    const auto& args = std::get<ReadSymbolArgs>(call.args);
    if (pool != nullptr) {
      ToolCallRequest req_copy = call.request;
      ReadSymbolArgs args_copy = args;
      std::string resolved_copy = call.resolved_path;
      pike::code_intel::SymbolCache cache_snapshot = state->symbol_cache;
      StartOffloadedReadItem(
          loop, state, index, call.request,
          [req_copy = std::move(req_copy), args_copy = std::move(args_copy),
           resolved_copy = std::move(resolved_copy),
           cache_snapshot = std::move(cache_snapshot)]() mutable
              -> pike::Result<OffloadedReadItemResult> {
            ToolOutcome out = ExecuteReadSymbol(req_copy, args_copy,
                                                resolved_copy, &cache_snapshot);
            return OffloadedReadItemResult{
                .outcome = std::move(out),
                .updated_cache = std::move(cache_snapshot)};
          });
      return;
    }
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    outcomes[index] = ExecuteReadSymbol(call.request, args, call.resolved_path,
                                        &state->symbol_cache);
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }
}

}  // namespace

pike::Result<std::optional<FileIdentity>> AuthorizeFileTarget(
    const std::string& resolved, std::string_view display_path) {
  struct stat st{};
  if (::lstat(resolved.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return std::optional<FileIdentity>{};
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot access '" + std::string{display_path} +
                          "': not a regular file");
  }
  return std::optional<FileIdentity>{IdentityOf(st)};
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
  auto opened = OpenRegularFile(resolved, args.path, authorized_identity);
  if (!opened.has_value()) {
    return FailOutcome(request, std::move(opened.error()));
  }

  std::vector<char> first_buf(kStreamChunkBytes);
  auto first_n = ReadChunkRetryIntr(opened->fd.fd, first_buf.data(),
                                    first_buf.size(), args.path);
  if (!first_n.has_value()) {
    return FailOutcome(request, std::move(first_n.error()));
  }
  const std::string_view initial_chunk{first_buf.data(),
                                       static_cast<std::size_t>(*first_n)};

  const auto header_bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(initial_chunk.data()),
      initial_chunk.size()};
  if (const auto mime = pike::DetectSupportedImageMimeType(header_bytes);
      mime.has_value()) {
    if (opened->stat_size > max_read_bytes ||
        initial_chunk.size() > max_read_bytes) {
      return FailOutcome(
          request, pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                   "file '" + args.path +
                                       "' exceeds the readable size limit"));
    }
    std::string image_data{initial_chunk};
    for (;;) {
      auto next_n = ReadChunkRetryIntr(opened->fd.fd, first_buf.data(),
                                       first_buf.size(), args.path);
      if (!next_n.has_value()) {
        return FailOutcome(request, std::move(next_n.error()));
      }
      if (*next_n == 0) {
        break;
      }
      const auto count = static_cast<std::size_t>(*next_n);
      if (image_data.size() + count > max_read_bytes) {
        return FailOutcome(
            request, pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                     "file '" + args.path +
                                         "' exceeds the readable size limit"));
      }
      image_data.append(first_buf.data(), count);
    }
    return FormatImageReadOutcome(request, image_data, *mime);
  }

  auto selected =
      StreamSelectTextLines(*opened, initial_chunk, args, max_read_bytes);
  if (!selected.has_value()) {
    return FailOutcome(request, std::move(selected.error()));
  }
  return FormatTextReadOutcome(request, std::move(*selected));
}

std::move_only_function<void()> StartReadGroup(
    pike::EventLoop& loop, pike::ProcDriver& procs,
    const ToolPipeline::Config& config,
    pike::code_intel::SymbolCache& symbol_cache, std::string_view session_id,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes,
    std::move_only_function<void()> on_done) {
  if (indices.empty()) {
    if (on_done) {
      on_done();
    }
    return {};
  }

  auto state = std::make_shared<ReadGroupState>(
      loop, procs, config, symbol_cache, std::string{session_id}, outcomes,
      std::move(on_done));
  for (const std::size_t index : indices) {
    if (validated[index].has_value()) {
      ++state->remaining;
    }
  }
  if (state->remaining == 0) {
    state->MaybeFinishGroup();
    return {};
  }

  for (const std::size_t index : indices) {
    const std::optional<ValidatedCall>& slot = validated[index];
    if (!slot.has_value()) {
      continue;
    }
    StartReadGroupEntry(loop, procs, state, index, *slot, outcomes);
  }

  if (state->finished) {
    return {};
  }
  return [state]() { state->CancelAll(); };
}

ToolOutcome ExecuteWrite(const ToolCallRequest& request, const WriteArgs& args,
                         const std::string& resolved,
                         std::optional<FileIdentity> authorized_identity) {
  if (const pike::Status st = CreateParentDirs(resolved); !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (const pike::Status st =
          WriteWholeFile(resolved, args.content, 0644, authorized_identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "wrote " + std::to_string(args.content.size()) +
                                " bytes to " + args.path);
}

ToolOutcome ExecuteEdit(const ToolCallRequest& request, const EditArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
  auto snapshot = ReadWholeFile(resolved, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }
  const std::string& data = snapshot->data;

  struct Match {
    std::size_t index{0};
    std::size_t length{0};
    std::size_t edit_index{0};
    const EditPair* edit{nullptr};
  };
  std::vector<Match> matches;
  matches.reserve(args.edits.size());
  for (std::size_t i = 0; i < args.edits.size(); ++i) {
    const EditPair& edit = args.edits[i];
    std::size_t occurrences = 0;
    std::size_t first = std::string::npos;
    std::size_t position = 0;
    while ((position = data.find(edit.old_text, position)) !=
           std::string::npos) {
      if (occurrences == 0) {
        first = position;
      }
      ++occurrences;
      position += edit.old_text.size();
    }
    const std::string label = "edits[" + std::to_string(i) + "].old_text";
    if (occurrences == 0) {
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                          "edit: " + label + " matched 0 locations in '" +
                              args.path + "' (must match exactly 1)"),
          label + " must match exactly one location, matched 0");
    }
    if (occurrences > 1) {
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                          "edit: " + label + " matched " +
                              std::to_string(occurrences) + " locations in '" +
                              args.path + "' (must match exactly 1)"),
          label + " must match exactly one location");
    }
    matches.push_back(Match{.index = first,
                            .length = edit.old_text.size(),
                            .edit_index = i,
                            .edit = &edit});
  }

  std::sort(
      matches.begin(), matches.end(),
      [](const Match& lhs, const Match& rhs) { return lhs.index < rhs.index; });
  for (std::size_t i = 1; i < matches.size(); ++i) {
    const Match& previous = matches[i - 1];
    const Match& current = matches[i];
    if (previous.index + previous.length > current.index) {
      return FailOutcome(
          request,
          pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "edit: edits[" + std::to_string(previous.edit_index) +
                  "] and edits[" + std::to_string(current.edit_index) +
                  "] overlap in '" + args.path +
                  "'; merge them into one edit or target disjoint regions"));
    }
  }

  std::string updated = data;
  for (auto it = matches.rbegin(); it != matches.rend(); ++it) {
    updated.replace(it->index, it->length, it->edit->new_text);
  }
  if (const pike::Status st =
          WriteWholeFile(resolved, updated, 0644, snapshot->identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  std::string summary = matches.size() == 1
                            ? ("edited " + args.path)
                            : ("edited " + args.path + " (" +
                               std::to_string(matches.size()) + " edits)");
  const std::string diff =
      MakeUnifiedDiff(data, updated, "a/" + args.path, "b/" + args.path);
  if (!diff.empty()) {
    summary.push_back('\n');
    summary += diff;
  }
  return OkOutcome(request, std::move(summary));
}

void ApplyBashSessionEnv(pike::ProcDriver::SpawnConfig& spawn,
                         const BashSessionEnv& env) {
  spawn.env_unset = {
      "PIKE_SESSION_ID",      "PIKE_SESSION_LOCATOR", "PIKE_MODEL",
      "PIKE_REASONING_LEVEL", "PIKE_PROVIDER",
  };
  if (!env.session_id.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_ID", env.session_id);
  }
  if (!env.session_locator.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_LOCATOR", env.session_locator);
  }
  if (!env.model.empty()) {
    spawn.env_set.emplace_back("PIKE_MODEL", env.model);
  }
  if (!env.reasoning_level.empty()) {
    spawn.env_set.emplace_back("PIKE_REASONING_LEVEL", env.reasoning_level);
  }
  if (!env.provider.empty()) {
    spawn.env_set.emplace_back("PIKE_PROVIDER", env.provider);
  }
}

ToolOutcome BashOutcome(const ToolCallRequest& request,
                        const pike::ProcDriver::Outcome& final,
                        const BashOutputResult& output,
                        pike::EventLoop::Milliseconds timeout,
                        double wall_time_seconds) {
  std::string content = "exit_code=" + std::to_string(final.exit_code) + "\n";
  content += output.body;

  auto build_structured = [&](int code) -> std::string {
    std::string j = "{\"output\":";
    AppendJsonEscaped(j, output.combined_output);
    j += ",\"truncated\":";
    j += output.truncated ? "true" : "false";
    j += ",\"exit_code\":";
    j += std::to_string(code);
    j += ",\"wall_time_seconds\":";
    j += std::format("{:.1f}", wall_time_seconds);
    if (output.spill_path.has_value()) {
      j += ",\"spill_path\":";
      AppendJsonEscaped(j, *output.spill_path);
    }
    j.push_back('}');
    return j;
  };

  switch (final.reason) {
    case pike::ProcDriver::ExitReason::kExited: {
      if (final.exit_code == 0) {
        ToolOutcome ok = OkOutcome(request, std::move(content));
        ok.structured_json = build_structured(0);
        return ok;
      }
      ToolOutcome fail =
          FailOutcome(request,
                      pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                      "bash: command exited with exit_code=" +
                                          std::to_string(final.exit_code)),
                      std::move(content));
      fail.structured_json = build_structured(final.exit_code);
      return fail;
    }
    case pike::ProcDriver::ExitReason::kSignaled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command terminated by signal " +
                                             std::to_string(final.term_signal)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kTimeout:
      return FailOutcome(
          request,
          pike::MakeError(
              pike::ErrorCode::kTimeout,
              std::format("bash: command timed out after {:.3g} seconds",
                          static_cast<double>(timeout.count()) / 1000.0)),
          std::move(content));
    case pike::ProcDriver::ExitReason::kCancelled: {
      if (output.drain_limit_reached) {
        ToolOutcome fail = FailOutcome(
            request,
            pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                            "bash: command output exceeded drain limit"),
            std::move(content));
        fail.structured_json = build_structured(-1);
        return fail;
      }
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"),
          std::move(content));
    }
    case pike::ProcDriver::ExitReason::kSpawnFailed:
      return FailOutcome(request,
                         final.SpawnError("bash: failed to exec subprocess"));
  }
  return FailOutcome(request, pike::MakeError(pike::ErrorCode::kInternal,
                                              "bash: unreachable exit reason"));
}

pike::EventLoop::Milliseconds BashTimeout(const BashArgs& args,
                                          const ToolPipeline::Config& config) {
  if (args.timeout_seconds.has_value()) {
    const auto ms =
        static_cast<std::int64_t>(std::llround(*args.timeout_seconds * 1000.0));
    return pike::EventLoop::Milliseconds{std::max<std::int64_t>(1, ms)};
  }
  return config.bash_default_timeout;
}

ToolOutcome ExecuteRepoOutline(const ToolCallRequest& request,
                               const RepoOutlineArgs& args,
                               const std::string& resolved_path,
                               pike::code_intel::SymbolCache* cache) {
  auto outlines = pike::code_intel::SymbolIndex::BuildRepoOutline(
      resolved_path, static_cast<std::size_t>(args.max_files), cache);
  if (!outlines.has_value()) {
    return FailOutcome(request, std::move(outlines.error()));
  }
  if (outlines->empty()) {
    return OkOutcome(request, "No supported source files found.");
  }
  std::string text;
  for (const pike::code_intel::FileOutline& file : *outlines) {
    if (!text.empty()) {
      text.push_back('\n');
    }
    text += file.relative_path + "\n";
    if (file.symbols.empty()) {
      text += "  (no top-level symbols)\n";
      continue;
    }
    for (const pike::code_intel::SymbolEntry& sym : file.symbols) {
      text += "  [";
      text.append(pike::code_intel::SymbolKindToString(sym.kind));
      text += "] " + sym.qualified_name + " (L" +
              std::to_string(sym.start_line) + "-L" +
              std::to_string(sym.end_line) + ")";
      if (!sym.signature.empty()) {
        text += ": " + sym.signature;
      }
      text.push_back('\n');
    }
  }
  return OkOutcome(request, std::move(text));
}

ToolOutcome ExecuteReadSymbol(const ToolCallRequest& request,
                              const ReadSymbolArgs& args,
                              const std::string& resolved_path,
                              pike::code_intel::SymbolCache* cache) {
  auto snippet = pike::code_intel::SymbolIndex::ReadSymbol(resolved_path,
                                                           args.symbol, cache);
  if (!snippet.has_value()) {
    return FailOutcome(request, std::move(snippet.error()));
  }
  std::string text = "[";
  text.append(pike::code_intel::SymbolKindToString(snippet->symbol.kind));
  text += "] " + snippet->symbol.qualified_name + " (lines " +
          std::to_string(snippet->symbol.start_line) + "-" +
          std::to_string(snippet->symbol.end_line) + ")\n";
  text += snippet->numbered_source;
  return OkOutcome(request, std::move(text));
}

}  // namespace pike::tools::detail
