#include "BuiltinFileTools.hpp"

#include "BuiltinSearchTools.hpp"
#include "OutputSpillover.hpp"
#include "UnifiedDiff.hpp"
#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/ImageUtils.hpp"

#include <fcntl.h>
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

pike::Result<int> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<FileIdentity> expected_identity = std::nullopt,
    FileIdentity* opened_identity = nullptr) {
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
  const int fd =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  struct stat opened{};
  if (::fstat(fd, &opened) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    ::close(fd);
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (!MatchesIdentity(opened, IdentityOf(st))) {
    ::close(fd);
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(opened, *expected_identity)) {
    ::close(fd);
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (opened_identity != nullptr) {
    *opened_identity = IdentityOf(opened);
  }
  return fd;
}

struct FileSnapshot {
  std::string data{};
  FileIdentity identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
  FileIdentity opened_identity{};
  PIKE_ASSIGN_OR_RETURN(
      const int fd,
      OpenRegularFile(path, path, expected_identity, &opened_identity));
  std::string data;
  char buffer[16384];
  bool truncated = false;
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + path + "': " + std::strerror(saved));
    }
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
  ::close(fd);
  if (truncated) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "file '" + path + "' exceeds the readable size limit");
  }
  return FileSnapshot{.data = std::move(data), .identity = opened_identity};
}

pike::Status WriteWholeFile(const std::string& path, std::string_view content,
                            mode_t mode,
                            std::optional<FileIdentity> expected_identity) {
  struct stat before{};
  bool found_regular = false;
  FileIdentity before_identity{};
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

  const int fd =
      ::open(path.c_str(),
             O_WRONLY | O_CREAT | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, mode);
  if (fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(TargetChanged("write", path));
    }
    if (errno == ENXIO || errno == EISDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot open '" + path + "' for writing: " + std::strerror(errno));
  }
  struct stat opened{};
  if (::fstat(fd, &opened) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write '" + path + "': not a regular file");
  }
  const FileIdentity opened_identity = IdentityOf(opened);
  if ((expected_identity.has_value() &&
       !(opened_identity == *expected_identity)) ||
      (found_regular && !(opened_identity == before_identity))) {
    ::close(fd);
    return std::unexpected(TargetChanged("write", path));
  }

  const int flags = ::fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
  if (::ftruncate(fd, 0) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot truncate '" + path + "': " + std::strerror(saved));
  }
  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot write '" + path + "': " + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }
  if (::close(fd) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(errno));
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

std::string SelectReadLines(const std::string& data, const ReadArgs& args) {
  std::vector<std::size_t> starts;
  starts.push_back(0);
  for (std::size_t i = 0; i < data.size(); ++i) {
    if (data[i] == '\n' && i + 1 < data.size()) {
      starts.push_back(i + 1);
    }
  }

  const std::size_t first = args.offset.value_or(1);
  std::string selected;
  if (first <= starts.size()) {
    std::size_t count = starts.size() - first + 1;
    if (args.limit.has_value()) {
      count = std::min(count, static_cast<std::size_t>(*args.limit));
    }
    const std::size_t begin = starts[first - 1];
    const std::size_t last_line = first - 1 + (count - 1);
    const std::size_t newline = data.find('\n', starts[last_line]);
    const std::size_t end =
        newline == std::string::npos ? data.size() : newline + 1;
    selected = data.substr(begin, end - begin);
  }
  return selected;
}

ToolOutcome FormatReadOutcome(const ToolCallRequest& request,
                              const ReadArgs& args, const std::string& data) {
  const auto bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
  if (const auto mime = pike::DetectSupportedImageMimeType(bytes);
      mime.has_value()) {
    const auto dims = pike::ParseImageDimensions(bytes, *mime);
    const std::string b64 = pike::Base64Encode(bytes);
    const std::string note =
        pike::FormatImageReadNote(*mime, dims, data.size(), true);

    ToolOutcome outcome = OkOutcome(request, note);
    outcome.content_blocks.push_back(pike::ai::TextBlock{.text = note});
    outcome.content_blocks.push_back(
        pike::ai::ImageBlock{.data = b64, .mime_type = *mime});

    std::string structured = "{\"type\":\"image\",\"data\":";
    AppendJsonEscaped(structured, b64);
    structured += ",\"mimeType\":";
    AppendJsonEscaped(structured, *mime);
    structured += ",\"note\":";
    AppendJsonEscaped(structured, note);
    structured.push_back('}');
    outcome.structured_json = std::move(structured);
    return outcome;
  }

  std::string selected = SelectReadLines(data, args);
  std::string structured;
  AppendJsonEscaped(structured, selected);
  ToolOutcome outcome = OkOutcome(request, std::move(selected));
  outcome.structured_json = std::move(structured);
  return outcome;
}

struct ReadTask {
  const ValidatedCall* call{nullptr};
  std::size_t outcome_index{0};
  int fd{-1};
  std::string data{};
  bool truncated{false};
  std::optional<pike::Error> error{};
  pike::OpId timer{0};
  bool done{false};
};

struct ReadGroupState : std::enable_shared_from_this<ReadGroupState> {
  static constexpr std::size_t kReadChunkBytes = std::size_t{16} * 1024;

  pike::EventLoop& loop;
  pike::ProcDriver& procs;
  const ToolPipeline::Config& config;
  std::vector<ToolOutcome>& outcomes;
  std::move_only_function<void()> on_done{};
  std::vector<std::shared_ptr<ReadTask>> tasks{};
  std::vector<std::move_only_function<void()>> search_cancels{};
  std::size_t remaining{0};
  bool finished{false};
  std::string session_id{};

  ReadGroupState(pike::EventLoop& loop_ref, pike::ProcDriver& procs_ref,
                 const ToolPipeline::Config& cfg, std::string sid,
                 std::vector<ToolOutcome>& outcomes_ref,
                 std::move_only_function<void()> done_cb)
      : loop(loop_ref),
        procs(procs_ref),
        config(cfg),
        outcomes(outcomes_ref),
        on_done(std::move(done_cb)),
        session_id(std::move(sid)) {}

  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase) const {
    if (config.observer) {
      config.observer(request, phase);
    }
  }

  void ScheduleNext(const std::shared_ptr<ReadTask>& task) {
    auto self = shared_from_this();
    task->timer =
        loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0}, [self, task] {
          task->timer = 0;
          self->Advance(task);
        });
  }

  void MaybeFinishGroup() {
    if (finished || remaining != 0) {
      return;
    }
    finished = true;
    search_cancels.clear();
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

  void Finish(const std::shared_ptr<ReadTask>& task) {
    if (task->done) {
      return;
    }
    task->done = true;
    if (task->timer != 0) {
      (void)loop.CancelTimer(task->timer);
      task->timer = 0;
    }
    if (task->fd >= 0) {
      ::close(task->fd);
      task->fd = -1;
    }
    const ValidatedCall& call = *task->call;
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    if (const auto& err = task->error; err.has_value()) {
      outcomes[task->outcome_index] = FailOutcome(call.request, *err);
    } else if (task->truncated) {
      outcomes[task->outcome_index] =
          FailOutcome(call.request,
                      pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                      "file '" + args.path +
                                          "' exceeds the readable size limit"));
    } else {
      outcomes[task->outcome_index] =
          FormatReadOutcome(call.request, args, task->data);
    }
    Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    CompleteOne();
  }

  void CancelAll() {
    if (finished) {
      return;
    }
    finished = true;
    for (auto& cancel_fn : search_cancels) {
      if (cancel_fn) {
        auto fn = std::move(cancel_fn);
        fn();
      }
    }
    search_cancels.clear();
    for (const auto& task : tasks) {
      if (task->done) {
        continue;
      }
      task->done = true;
      if (task->timer != 0) {
        (void)loop.CancelTimer(task->timer);
        task->timer = 0;
      }
      if (task->fd >= 0) {
        ::close(task->fd);
        task->fd = -1;
      }
      outcomes[task->outcome_index] = FailOutcome(
          task->call->request,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
      Notify(task->call->request, ToolPipeline::ExecutionPhase::kFinished);
    }
    remaining = 0;
    auto cb = std::move(on_done);
    if (cb) {
      cb();
    }
  }

  void Advance(const std::shared_ptr<ReadTask>& task) {
    if (task->done || finished) {
      return;
    }
    const ValidatedCall& call = *task->call;
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    const std::size_t cap = config.max_read_bytes;
    if (task->data.size() > cap) {
      task->truncated = true;
      Finish(task);
      return;
    }
    const std::size_t room =
        std::min<std::size_t>(kReadChunkBytes, cap + 1 - task->data.size());
    char buffer[kReadChunkBytes];
    const ssize_t n = ::read(task->fd, buffer, room);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        ScheduleNext(task);
        return;
      }
      task->error = pike::MakeError(
          pike::ErrorCode::kIoError,
          "cannot read '" + args.path + "': " + std::strerror(errno));
      Finish(task);
      return;
    }
    if (n == 0) {
      if (task->data.size() > cap) {
        task->truncated = true;
      }
      Finish(task);
      return;
    }
    task->data.append(buffer, static_cast<std::size_t>(n));
    if (config.output_observer) {
      config.output_observer(ToolOutputChunk{
          .tool_call_id = call.request.id,
          .tool_name = call.request.name,
          .stream = ToolOutputStream::kStdout,
          .text = std::string{buffer, static_cast<std::size_t>(n)},
      });
    }
    if (task->data.size() > cap) {
      task->truncated = true;
      Finish(task);
      return;
    }
    ScheduleNext(task);
  }
};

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
    state->search_cancels.push_back([weak_state = std::move(weak_state), index,
                                     req = call.request, done_flag,
                                     cancel = std::move(op.cancel)]() mutable {
      if (*done_flag) return;
      *done_flag = true;
      if (cancel) cancel();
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
  if (call.spec->kind == ToolKind::kRead) {
    auto task = std::make_shared<ReadTask>();
    task->call = &call;
    task->outcome_index = index;
    state->tasks.push_back(task);
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    const pike::Result<int> opened = OpenRegularFile(
        call.resolved_path, args.path, call.authorized_identity);
    if (!opened.has_value()) {
      task->error = opened.error();
      state->Finish(task);
      return;
    }
    task->fd = *opened;
    state->ScheduleNext(task);
    return;
  }
  if (call.spec->kind == ToolKind::kLs) {
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    const auto& args = std::get<LsParams>(call.args);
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
      return StartGrep(loop, procs, args, call.resolved_path, std::move(cb));
    });
    return;
  }
  if (call.spec->kind == ToolKind::kFind) {
    const auto& args = std::get<FindParams>(call.args);
    StartReadGroupSearchCall(state, index, call, false, [&](auto cb) {
      return StartFind(loop, procs, args, call.resolved_path, std::move(cb));
    });
    return;
  }
  if (call.spec->kind == ToolKind::kRepoOutline) {
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    outcomes[index] = ExecuteRepoOutline(
        call.request, std::get<RepoOutlineArgs>(call.args), call.resolved_path);
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    state->CompleteOne();
    return;
  }
  if (call.spec->kind == ToolKind::kReadSymbol) {
    state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
    outcomes[index] = ExecuteReadSymbol(
        call.request, std::get<ReadSymbolArgs>(call.args), call.resolved_path);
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
  auto snapshot = ReadWholeFile(resolved, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }
  return FormatReadOutcome(request, args, snapshot->data);
}

std::move_only_function<void()> StartReadGroup(
    pike::EventLoop& loop, pike::ProcDriver& procs,
    const ToolPipeline::Config& config, std::string_view session_id,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes,
    std::move_only_function<void()> on_done) {
  if (indices.empty()) {
    if (on_done) {
      on_done();
    }
    return {};
  }

  auto state = std::make_shared<ReadGroupState>(loop, procs, config,
                                                std::string{session_id},
                                                outcomes, std::move(on_done));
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
                               const std::string& resolved_path) {
  auto outlines = pike::code_intel::SymbolIndex::BuildRepoOutline(
      resolved_path, static_cast<std::size_t>(args.max_files));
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
                              const std::string& resolved_path) {
  auto snippet =
      pike::code_intel::SymbolIndex::ReadSymbol(resolved_path, args.symbol);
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
