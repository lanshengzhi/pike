#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/support/ProcDriver.hpp>

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {
namespace {

// ---- Built-in tool registry -------------------------------------------------

enum class ToolKind : std::uint8_t { kReadFile, kWriteFile, kEditFile, kBash };

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  std::string_view description;
  std::string_view parameters_schema;  // JSON Schema object for `arguments`.
};

constexpr std::string_view kReadFileSchema = R"({"type":"object","properties":{"path":{"type":"string","description":"Workspace-relative or absolute path to read."},"offset":{"type":"integer","minimum":1,"description":"1-based line number of the first line returned."},"limit":{"type":"integer","minimum":1,"description":"Maximum number of lines returned."}},"required":["path"],"additionalProperties":false})";
constexpr std::string_view kWriteFileSchema = R"({"type":"object","properties":{"path":{"type":"string","description":"Workspace-relative or absolute path to write."},"content":{"type":"string","description":"Complete new file content."}},"required":["path","content"],"additionalProperties":false})";
constexpr std::string_view kEditFileSchema = R"({"type":"object","properties":{"path":{"type":"string","description":"Workspace-relative or absolute path to edit."},"old_text":{"type":"string","description":"Exact text to replace; must occur exactly once."},"new_text":{"type":"string","description":"Replacement text."}},"required":["path","old_text","new_text"],"additionalProperties":false})";
constexpr std::string_view kBashSchema = R"({"type":"object","properties":{"command":{"type":"string","description":"Shell command executed with /bin/sh -c inside the workspace."},"timeout_ms":{"type":"integer","minimum":1,"description":"Per-invocation timeout ceiling in milliseconds."}},"required":["command"],"additionalProperties":false})";

constexpr ToolSpec kToolSpecs[] = {
    ToolSpec{.name = "read_file",
             .kind = ToolKind::kReadFile,
             .read_only = true,
             .description = "Read a workspace file, optionally by line offset and limit.",
             .parameters_schema = kReadFileSchema},
    ToolSpec{.name = "write_file",
             .kind = ToolKind::kWriteFile,
             .read_only = false,
             .description = "Write a workspace file, creating missing parent directories.",
             .parameters_schema = kWriteFileSchema},
    ToolSpec{.name = "edit_file",
             .kind = ToolKind::kEditFile,
             .read_only = false,
             .description = "Replace exactly one unique occurrence of exact text in a workspace file.",
             .parameters_schema = kEditFileSchema},
    ToolSpec{.name = "bash",
             .kind = ToolKind::kBash,
             .read_only = false,
             .description = "Execute a shell command asynchronously inside the workspace.",
             .parameters_schema = kBashSchema},
};

const ToolSpec* FindTool(std::string_view name) {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

// ---- Argument structs -------------------------------------------------------
// Wire structs keep required strings optional so a missing field is distinct
// from an explicitly empty value (write_file with no `content` must never
// truncate a file). Unknown keys are schema violations.

struct ReadFileWire {
  std::optional<std::string> path{};
  std::optional<std::uint64_t> offset{};
  std::optional<std::uint64_t> limit{};
};
struct WriteFileWire {
  std::optional<std::string> path{};
  std::optional<std::string> content{};
};
struct EditFileWire {
  std::optional<std::string> path{};
  std::optional<std::string> old_text{};
  std::optional<std::string> new_text{};
};
struct BashWire {
  std::optional<std::string> command{};
  std::optional<std::uint64_t> timeout_ms{};
};

struct ReadFileArgs {
  std::string path{};
  std::optional<std::uint64_t> offset{};
  std::optional<std::uint64_t> limit{};
};
struct WriteFileArgs {
  std::string path{};
  std::string content{};
};
struct EditFileArgs {
  std::string path{};
  std::string old_text{};
  std::string new_text{};
};
struct BashArgs {
  std::string command{};
  std::optional<std::uint64_t> timeout_ms{};
};

template <typename T>
pike::Result<T> ParseArguments(std::string_view tool, std::string_view arguments) {
  T parsed{};
  const auto ec = glz::read<glz::opts{.error_on_unknown_keys = true}>(
      parsed, arguments);
  if (ec) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool} +
            ": arguments are not valid JSON for the tool schema: " +
            glz::format_error(ec, arguments));
  }
  return parsed;
}

pike::Error MissingRequired(std::string_view tool, std::string_view field) {
  return pike::MakeError(
      pike::ErrorCode::kToolValidationFailed,
      std::string{tool} + ": missing required string field '" +
          std::string{field} + "'");
}

// ---- Filesystem helpers ------------------------------------------------------

std::string ParentPath(std::string_view absolute) {
  if (absolute.empty() || absolute == "/") {
    return "/";
  }
  const std::size_t slash = absolute.find_last_of('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string{absolute.substr(0, slash)};
}

std::string JoinPath(std::string_view parent, std::string_view child) {
  if (parent == "/") {
    return "/" + std::string{child};
  }
  return std::string{parent} + "/" + std::string{child};
}

bool IsWithinRoot(std::string_view path, std::string_view root) {
  if (root == "/") {
    return !path.empty() && path.front() == '/';
  }
  if (path == root) {
    return true;
  }
  return path.size() > root.size() &&
         path.compare(0, root.size(), root) == 0 &&
         path[root.size()] == '/';
}

pike::Result<int> OpenRegularFile(const std::string& path,
                                  std::string_view display_path) {
  // stat() before open rejects FIFOs, sockets, devices and directories with a
  // structured error instead of entering the reactor (where a non-blocking
  // read of, say, a FIFO with a live writer can spin 0ms timers forever).
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} + "': " +
                          std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot open '" + std::string{display_path} +
                          "': not a regular file");
  }
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} + "': " +
                          std::strerror(errno));
  }
  // fstat() after open closes the stat/open race: the path could have been
  // swapped for a special file between the two calls.
  struct stat opened {};
  if (::fstat(fd, &opened) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} + "': " +
                          std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot open '" + std::string{display_path} +
                          "': not a regular file");
  }
  return fd;
}

pike::Result<std::string> ReadWholeFile(const std::string& path, std::size_t max_bytes) {
  PIKE_ASSIGN_OR_RETURN(const int fd, OpenRegularFile(path, path));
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
  return data;
}

pike::Status WriteWholeFile(const std::string& path, std::string_view content,
                            mode_t mode) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  if (fd < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot open '" + path + "' for writing: " + std::strerror(errno));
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

// mkdir -p for the parent of `path` (path components are already verified to
// live inside the workspace).
pike::Status CreateParentDirs(const std::string& path) {
  const std::size_t last_slash = path.find_last_of('/');
  if (last_slash == std::string::npos || last_slash == 0) {
    return pike::Ok();
  }
  std::string prefix = path.substr(0, last_slash);
  for (std::size_t i = 1; i < prefix.size(); ++i) {
    if (prefix[i] != '/') {
      continue;
    }
    const std::string partial = prefix.substr(0, i);
    if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot create directory '" + partial + "': " +
                            std::strerror(errno));
    }
  }
  if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create directory '" + prefix + "': " +
                          std::strerror(errno));
  }
  return pike::Ok();
}

// ---- Validated call representation ------------------------------------------

// A dynamically registered tool entry. Owned through a unique_ptr in Impl so
// the pointer stays valid across later registrations.
struct DynamicEntry {
  pike::ai::ToolSchema schema{};
  std::function<pike::Result<std::string>(const ToolCallRequest&)> handler{};
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec;  // nullptr for a dynamic tool.
  const DynamicEntry* dynamic{nullptr};
  std::variant<ReadFileArgs, WriteFileArgs, EditFileArgs, BashArgs> args;
  std::string resolved_path{};  // File tools: workspace-absolute target.
};

// ---- Executors (Execute stage) ----------------------------------------------

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = true,
                     .content = std::move(content),
                     .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail = {}) {
  ToolOutcome outcome{.tool_call_id = request.id,
                      .name = request.name,
                      .success = false,
                      .content = std::move(detail),
                      .error = std::move(error)};
  return outcome;
}

std::string SelectReadLines(const std::string& data, const ReadFileArgs& args) {
  // Locate line boundaries: line i starts at offsets[i]; a line's slice runs
  // up to and including its terminating newline when one exists.
  std::vector<std::size_t> starts;
  starts.push_back(0);
  for (std::size_t i = 0; i < data.size(); ++i) {
    if (data[i] == '\n' && i + 1 < data.size()) {
      starts.push_back(i + 1);
    }
  }

  const std::size_t first = args.offset.value_or(1);  // 1-based.
  std::string selected;
  if (first <= starts.size()) {
    std::size_t count = starts.size() - first + 1;
    if (args.limit.has_value()) {
      count = std::min(count, static_cast<std::size_t>(*args.limit));
    }
    const std::size_t begin = starts[first - 1];
    // End just past the last selected line's newline, or at EOF when the
    // file has no trailing newline.
    const std::size_t last_line = first - 1 + (count - 1);
    const std::size_t newline = data.find('\n', starts[last_line]);
    const std::size_t end =
        newline == std::string::npos ? data.size() : newline + 1;
    selected = data.substr(begin, end - begin);
  }
  return selected;
}

ToolOutcome ExecuteReadFile(const ToolCallRequest& request, const ReadFileArgs& args,
                            const std::string& resolved, std::size_t max_read_bytes) {
  auto data = ReadWholeFile(resolved, max_read_bytes);
  if (!data.has_value()) {
    return FailOutcome(request, std::move(data.error()));
  }
  return OkOutcome(request, SelectReadLines(*data, args));
}

// Stage 4 for one read-only group: every read is opened and advanced through
// reactor-scheduled chunk reads before the group completes, so operations
// overlap on the single reactor thread without blocking it. The large read in
// tests deliberately finishes after a tiny read requested later, proving the
// group is genuinely in flight together rather than a sequential loop.
void ExecuteReadGroup(
    pike::EventLoop& loop, const ToolPipeline::Config& config,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes) {
  if (indices.empty()) {
    return;
  }
  constexpr std::size_t kReadChunkBytes = 16 * 1024;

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

  const pike::OpId group = loop.CreateOp();
  std::size_t remaining = indices.size();
  std::vector<std::shared_ptr<ReadTask>> tasks;
  tasks.reserve(indices.size());

  const auto notify = [&config](const ToolCallRequest& request,
                                ToolPipeline::ExecutionPhase phase) {
    if (config.observer) {
      config.observer(request, phase);
    }
  };

  std::function<void(const std::shared_ptr<ReadTask>&)> advance;
  const auto schedule_next = [&loop, &advance](
                                 const std::shared_ptr<ReadTask>& task) {
    task->timer = loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0}, [&advance, task] { advance(task); });
  };

  const auto finish = [&](const std::shared_ptr<ReadTask>& task) {
    if (task->done) {
      return;
    }
    task->done = true;
    if (task->fd >= 0) {
      ::close(task->fd);
      task->fd = -1;
    }
    const ValidatedCall& call = *task->call;
    const ReadFileArgs& args = std::get<ReadFileArgs>(call.args);
    if (task->error.has_value()) {
      outcomes[task->outcome_index] =
          FailOutcome(call.request, *task->error);
    } else if (task->truncated) {
      outcomes[task->outcome_index] = FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                          "file '" + args.path +
                              "' exceeds the readable size limit"));
    } else {
      outcomes[task->outcome_index] =
          OkOutcome(call.request, SelectReadLines(task->data, args));
    }
    notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    if (--remaining == 0) {
      loop.Complete(group);
    }
  };

  advance = [&](const std::shared_ptr<ReadTask>& task) {
    if (task->done) {
      return;
    }
    const ValidatedCall& call = *task->call;
    const ReadFileArgs& args = std::get<ReadFileArgs>(call.args);
    const std::size_t cap = config.max_read_bytes;
    if (task->data.size() > cap) {
      task->truncated = true;
      finish(task);
      return;
    }
    const std::size_t room =
        std::min<std::size_t>(kReadChunkBytes, cap + 1 - task->data.size());
    char buffer[kReadChunkBytes];
    const ssize_t n = ::read(task->fd, buffer, room);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        schedule_next(task);
        return;
      }
      task->error =
          pike::MakeError(pike::ErrorCode::kIoError,
                          "cannot read '" + args.path +
                              "': " + std::strerror(errno));
      finish(task);
      return;
    }
    if (n == 0) {
      if (task->data.size() > cap) {
        task->truncated = true;
      }
      finish(task);
      return;
    }
    task->data.append(buffer, static_cast<std::size_t>(n));
    if (task->data.size() > cap) {
      task->truncated = true;
      finish(task);
      return;
    }
    schedule_next(task);
  };

  for (const std::size_t index : indices) {
    auto task = std::make_shared<ReadTask>();
    task->call = &*validated[index];
    task->outcome_index = index;
    tasks.push_back(task);
    const ReadFileArgs& args = std::get<ReadFileArgs>(task->call->args);
    notify(task->call->request, ToolPipeline::ExecutionPhase::kStarted);
    const pike::Result<int> opened =
        OpenRegularFile(task->call->resolved_path, args.path);
    if (!opened.has_value()) {
      task->error = opened.error();
      finish(task);
      continue;
    }
    task->fd = *opened;
    schedule_next(task);
  }

  if (remaining == 0) {
    loop.Complete(group);
  }
  const pike::Status pumped = loop.RunUntil(
      group, pike::EventLoop::Now() + std::chrono::seconds{30});
  if (!pumped.has_value()) {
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
      outcomes[task->outcome_index] =
          FailOutcome(task->call->request, pumped.error());
      notify(task->call->request, ToolPipeline::ExecutionPhase::kFinished);
    }
  }
}

ToolOutcome ExecuteWriteFile(const ToolCallRequest& request, const WriteFileArgs& args,
                             const std::string& resolved) {
  if (const pike::Status st = CreateParentDirs(resolved); !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (const pike::Status st = WriteWholeFile(resolved, args.content, 0644);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "wrote " + std::to_string(args.content.size()) +
                                " bytes to " + args.path);
}

ToolOutcome ExecuteEditFile(const ToolCallRequest& request, const EditFileArgs& args,
                            const std::string& resolved, std::size_t max_read_bytes) {
  auto data = ReadWholeFile(resolved, max_read_bytes);
  if (!data.has_value()) {
    return FailOutcome(request, std::move(data.error()));
  }

  // Count non-overlapping occurrences, left to right.
  std::size_t occurrences = 0;
  std::size_t position = 0;
  while ((position = data->find(args.old_text, position)) != std::string::npos) {
    ++occurrences;
    position += args.old_text.size();
  }
  if (occurrences == 0) {
    return FailOutcome(request,
                       pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                       "edit_file: old_text matched 0 locations in '" +
                                           args.path + "' (must match exactly 1)"),
                       "old_text must match exactly one location, matched 0");
  }
  if (occurrences > 1) {
    return FailOutcome(request,
                       pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                       "edit_file: old_text matched " +
                                           std::to_string(occurrences) + " locations in '" +
                                           args.path + "' (must match exactly 1)"),
                       "old_text must match exactly one location");
  }

  const std::size_t at = data->find(args.old_text);
  std::string updated = *data;
  updated.replace(at, args.old_text.size(), args.new_text);
  if (const pike::Status st = WriteWholeFile(resolved, updated, 0644);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "edited " + args.path);
}

ToolOutcome ExecuteBash(const ToolCallRequest& request, const BashArgs& args,
                        const ToolPipeline::Config& config, pike::ProcDriver& procs,
                        pike::EventLoop& loop) {
  using pike::EventLoop;
  const EventLoop::Milliseconds timeout =
      args.timeout_ms.has_value()
          ? EventLoop::Milliseconds{static_cast<int64_t>(*args.timeout_ms)}
          : config.bash_default_timeout;

  pike::ProcDriver::Outcome final{};
  const auto spawned =
      procs.Spawn({"/bin/sh", "-c", args.command},
                  pike::ProcDriver::SpawnConfig{
                      .max_output_bytes = config.max_output_bytes,
                      .deadline = EventLoop::Now() + timeout,
                      .working_directory = config.workspace_root,
                  },
                  [](pike::ProcDriver::Stream, std::string_view) {},
                  [&final](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
                    final = outcome;
                  });
  if (!spawned.has_value()) {
    return FailOutcome(request, std::move(spawned.error()));
  }
  // Pump the reactor until the child is reaped. The driver enforces the
  // deadline itself (SIGKILL on the process group); the pump deadline is a
  // larger bound that should only fire on reactor malfunction.
  const pike::Status pump = loop.RunUntil(*spawned, EventLoop::Now() + timeout +
                                                      std::chrono::seconds(30));
  if (!pump.has_value()) {
    return FailOutcome(request, pump.error());
  }

  std::string content = "exit_code=" + std::to_string(final.exit_code) + "\n";
  content += final.stdout_data;
  if (!final.stderr_data.empty()) {
    if (final.stdout_data.empty() || final.stdout_data.back() != '\n') {
      content += '\n';
    }
    content += "[stderr]\n";
    content += final.stderr_data;
  }
  if (final.stdout_truncated || final.stderr_truncated) {
    content += "\n[output truncated]\n";
  }

  switch (final.reason) {
    case pike::ProcDriver::ExitReason::kExited:
      if (final.exit_code == 0) {
        return OkOutcome(request, std::move(content));
      }
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command exited with exit_code=" +
                                             std::to_string(final.exit_code)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kSignaled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command terminated by signal " +
                                             std::to_string(final.term_signal)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kTimeout:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kTimeout,
                                         "bash: command timed out after " +
                                             std::to_string(timeout.count()) + "ms"),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kCancelled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kCancelled,
                                         "bash: command was cancelled"),
                         std::move(content));
  }
  return FailOutcome(request, pike::MakeError(pike::ErrorCode::kInternal,
                                              "bash: unreachable exit reason"));
}

}  // namespace

struct ToolPipeline::Impl {
  Impl(pike::EventLoop& loop_ref, Config cfg)
      : loop(loop_ref), config(std::move(cfg)), procs(loop_ref) {
    if (config.workspace_root.empty()) {
      config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                     "tool pipeline requires a workspace_root");
      return;
    }
    char resolved[PATH_MAX];
    if (::realpath(config.workspace_root.c_str(), resolved) == nullptr) {
      config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                     "workspace_root '" + config.workspace_root +
                                         "' is not an existing directory: " +
                                         std::strerror(errno));
      return;
    }
    config.workspace_root = resolved;
  }

  // Resolve a tool-supplied path against the workspace with POSIX symlink
  // semantics: existing components are canonicalized through realpath while
  // '..' still applies to the resolved parent, and a missing tail is appended
  // lexically. The final canonical path must stay inside the workspace.
  // Authorize stage.
  pike::Result<std::string> ResolveInWorkspace(const std::string& path) const {
    const std::string& root = config.workspace_root;
    std::string current = path.starts_with('/') ? "/" : root;
    std::string_view rest = path;
    if (path.starts_with('/')) {
      const std::size_t first = path.find_first_not_of('/');
      rest = first == std::string::npos ? std::string_view{}
                                        : std::string_view{path}.substr(first);
    }

    std::vector<std::string> pending;
    bool missing = false;
    std::size_t pos = 0;
    while (pos <= rest.size()) {
      const std::size_t slash = rest.find('/', pos);
      const std::size_t end =
          slash == std::string_view::npos ? rest.size() : slash;
      const std::string_view component = rest.substr(pos, end - pos);
      pos = slash == std::string_view::npos ? rest.size() + 1 : slash + 1;
      if (component.empty() || component == ".") {
        continue;
      }
      if (component == "..") {
        if (missing) {
          if (!pending.empty()) {
            pending.pop_back();
          } else {
            current = ParentPath(current);
          }
        } else {
          current = ParentPath(current);
        }
        continue;
      }
      if (missing) {
        pending.emplace_back(component);
        continue;
      }

      const std::string next = JoinPath(current, component);
      struct stat st {};
      if (::lstat(next.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
          char resolved[PATH_MAX];
          if (::realpath(next.c_str(), resolved) == nullptr) {
            return pike::Fail(
                pike::ErrorCode::kInvalidArgument,
                "path '" + path +
                    "' contains a dangling or unresolvable symlink");
          }
          current = resolved;
        } else {
          current = next;
        }
      } else if (errno == ENOENT) {
        missing = true;
        pending.emplace_back(component);
      } else {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "cannot resolve path '" + path + "': " + std::strerror(errno));
      }
    }

    for (const std::string& component : pending) {
      current = JoinPath(current, component);
    }
    if (!IsWithinRoot(current, root)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "path '" + path + "' escapes the workspace root");
    }
    return current;
  }

  // Validate one call: parse arguments and check schema constraints. A
  // missing required field is reported distinctly from an explicit empty
  // value; write_file content may be empty but must be present.
  const DynamicEntry* FindDynamic(std::string_view name) const {
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->schema.name == name) {
        return entry.get();
      }
    }
    return nullptr;
  }

  pike::Result<ValidatedCall> Validate(const ToolCallRequest& call) const {
    const ToolSpec* spec = FindTool(call.name);
    if (spec == nullptr) {
      const DynamicEntry* dynamic = FindDynamic(call.name);
      if (dynamic == nullptr) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "unknown tool '" + call.name + "'");
      }
      // Stage 1 for dynamic tools: arguments must be a JSON object. The
      // per-tool schema is the remote server's business (MCP tools/call
      // validates it), but a non-object payload is already invalid here.
      const std::string empty_object = "{}";
      const std::string_view arguments =
          call.arguments.empty() ? std::string_view{empty_object}
                                 : std::string_view{call.arguments};
      glz::generic document{};
      if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
              document, arguments);
          ec) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          call.name + ": arguments are not valid JSON: " +
                              glz::format_error(ec, arguments));
      }
      if (!document.is_object()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          call.name + ": arguments must be a JSON object");
      }
      ValidatedCall validated{.request = call,
                              .spec = nullptr,
                              .dynamic = dynamic,
                              .args = ReadFileArgs{}};
      return validated;
    }
    ValidatedCall validated{.request = call, .spec = spec, .args = ReadFileArgs{}};
    switch (spec->kind) {
      case ToolKind::kReadFile: {
        PIKE_ASSIGN_OR_RETURN(
            auto wire, (ParseArguments<ReadFileWire>(call.name, call.arguments)));
        if (!wire.path.has_value()) {
          return std::unexpected(MissingRequired(call.name, "path"));
        }
        if (wire.path->empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: path must be a non-empty string");
        }
        if (wire.offset.has_value() && *wire.offset == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: offset must be >= 1");
        }
        if (wire.limit.has_value() && *wire.limit == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: limit must be >= 1");
        }
        validated.args = ReadFileArgs{.path = std::move(*wire.path),
                                      .offset = wire.offset,
                                      .limit = wire.limit};
        break;
      }
      case ToolKind::kWriteFile: {
        PIKE_ASSIGN_OR_RETURN(
            auto wire, (ParseArguments<WriteFileWire>(call.name, call.arguments)));
        if (!wire.path.has_value()) {
          return std::unexpected(MissingRequired(call.name, "path"));
        }
        if (!wire.content.has_value()) {
          return std::unexpected(MissingRequired(call.name, "content"));
        }
        if (wire.path->empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "write_file: path must be a non-empty string");
        }
        validated.args = WriteFileArgs{.path = std::move(*wire.path),
                                       .content = std::move(*wire.content)};
        break;
      }
      case ToolKind::kEditFile: {
        PIKE_ASSIGN_OR_RETURN(
            auto wire, (ParseArguments<EditFileWire>(call.name, call.arguments)));
        if (!wire.path.has_value()) {
          return std::unexpected(MissingRequired(call.name, "path"));
        }
        if (!wire.old_text.has_value()) {
          return std::unexpected(MissingRequired(call.name, "old_text"));
        }
        if (!wire.new_text.has_value()) {
          return std::unexpected(MissingRequired(call.name, "new_text"));
        }
        if (wire.path->empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_file: path must be a non-empty string");
        }
        if (wire.old_text->empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_file: old_text must be non-empty");
        }
        validated.args =
            EditFileArgs{.path = std::move(*wire.path),
                         .old_text = std::move(*wire.old_text),
                         .new_text = std::move(*wire.new_text)};
        break;
      }
      case ToolKind::kBash: {
        PIKE_ASSIGN_OR_RETURN(
            auto wire, (ParseArguments<BashWire>(call.name, call.arguments)));
        if (!wire.command.has_value()) {
          return std::unexpected(MissingRequired(call.name, "command"));
        }
        if (wire.command->empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "bash: command must be a non-empty string");
        }
        if (wire.timeout_ms.has_value() && *wire.timeout_ms == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "bash: timeout_ms must be >= 1");
        }
        validated.args = BashArgs{.command = std::move(*wire.command),
                                  .timeout_ms = wire.timeout_ms};
        break;
      }
    }
    return validated;
  }

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  std::optional<pike::Error> config_error;
  std::vector<std::unique_ptr<DynamicEntry>> dynamic_tools;
};

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

ToolPipeline::~ToolPipeline() = default;

std::vector<pike::ai::ToolSchema> ToolPipeline::ToolSchemas() const {
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(std::size(kToolSpecs) + impl_->dynamic_tools.size());
  for (const ToolSpec& spec : kToolSpecs) {
    schemas.push_back(pike::ai::ToolSchema{
        .name = std::string{spec.name},
        .description = std::string{spec.description},
        .parameters_json = std::string{spec.parameters_schema},
    });
  }
  for (const std::unique_ptr<DynamicEntry>& entry : impl_->dynamic_tools) {
    schemas.push_back(entry->schema);
  }
  return schemas;
}

Status ToolPipeline::RegisterTool(DynamicTool tool) {
  if (tool.schema.name.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a non-empty tool name");
  }
  if (!tool.handler) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a handler for '" +
                    tool.schema.name + "'");
  }
  if (FindTool(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "dynamic tool '" + tool.schema.name +
                    "' conflicts with a built-in tool");
  }
  if (impl_->FindDynamic(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "dynamic tool '" + tool.schema.name + "' is already registered");
  }
  if (tool.schema.parameters_json.empty()) {
    tool.schema.parameters_json = R"({"type":"object"})";
  }
  glz::generic schema{};
  if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
          schema, tool.schema.parameters_json);
      ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "dynamic tool '" + tool.schema.name +
                    "' has an invalid parameters schema: " +
                    glz::format_error(ec, tool.schema.parameters_json));
  }
  if (!schema.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "dynamic tool '" + tool.schema.name +
                    "' parameters schema must be a JSON object");
  }
  auto entry = std::make_unique<DynamicEntry>();
  entry->schema = std::move(tool.schema);
  entry->handler = std::move(tool.handler);
  impl_->dynamic_tools.push_back(std::move(entry));
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  for (auto it = impl_->dynamic_tools.begin();
       it != impl_->dynamic_tools.end(); ++it) {
    if ((*it)->schema.name == name) {
      impl_->dynamic_tools.erase(it);
      return true;
    }
  }
  return false;
}

bool ToolPipeline::HasTool(std::string_view name) const {
  return FindTool(name) != nullptr || impl_->FindDynamic(name) != nullptr;
}

std::vector<ToolOutcome> ToolPipeline::Execute(std::span<const ToolCallRequest> calls) {
  std::vector<ToolOutcome> outcomes(calls.size());
  if (impl_->config_error.has_value()) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      outcomes[i] = FailOutcome(calls[i], *impl_->config_error);
    }
    return outcomes;
  }

  // Stage 1 (Validate) and Stage 2 (Authorize). Failures become outcomes but
  // never abort the batch.
  std::vector<std::optional<ValidatedCall>> validated(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = impl_->Validate(calls[i]);
    if (!checked.has_value()) {
      outcomes[i] = FailOutcome(calls[i], std::move(checked.error()));
      continue;
    }
    if (checked->spec != nullptr && checked->spec->kind != ToolKind::kBash) {
      std::string path;
      switch (checked->spec->kind) {
        case ToolKind::kReadFile:
          path = std::get<ReadFileArgs>(checked->args).path;
          break;
        case ToolKind::kWriteFile:
          path = std::get<WriteFileArgs>(checked->args).path;
          break;
        case ToolKind::kEditFile:
          path = std::get<EditFileArgs>(checked->args).path;
          break;
        case ToolKind::kBash:
          break;
      }
      auto resolved = impl_->ResolveInWorkspace(path);
      if (!resolved.has_value()) {
        outcomes[i] = FailOutcome(calls[i], std::move(resolved.error()));
        continue;
      }
      checked->resolved_path = std::move(*resolved);
    }
    validated[i] = std::move(*checked);
  }

  // Stage 3 (Schedule): maximal read-only groups run concurrently at their
  // stream position; write/shell tools keep strict request order.
  enum class StepKind : std::uint8_t { kReadGroup, kSerial };
  struct Step {
    StepKind kind;
    std::size_t begin;  // kReadGroup: [begin, end) indexes; kSerial: index.
    std::size_t end;
  };
  std::vector<Step> schedule;
  for (std::size_t i = 0; i < calls.size();) {
    if (!validated[i].has_value()) {
      ++i;  // Already failed validation/authorization; no scheduling needed.
      continue;
    }
    if (validated[i]->spec != nullptr && validated[i]->spec->read_only) {
      const std::size_t begin = i;
      while (i < calls.size() && validated[i].has_value() &&
             validated[i]->spec != nullptr &&
             validated[i]->spec->read_only) {
        ++i;
      }
      schedule.push_back(Step{.kind = StepKind::kReadGroup, .begin = begin, .end = i});
    } else {
      schedule.push_back(Step{.kind = StepKind::kSerial, .begin = i, .end = i + 1});
      ++i;
    }
  }

  // Stage 4 (Execute).
  auto execute_one = [this](const ValidatedCall& call) -> ToolOutcome {
    if (impl_->config.observer) {
      impl_->config.observer(call.request,
                             ToolPipeline::ExecutionPhase::kStarted);
    }
    ToolOutcome outcome = [&]() -> ToolOutcome {
      if (call.spec == nullptr) {
        // Dynamic (e.g. MCP) tool: the handler owns its own deadline and
        // returns model-facing content or a structured failure.
        if (call.dynamic == nullptr) {
          return FailOutcome(
              call.request,
              pike::MakeError(pike::ErrorCode::kInternal,
                              "dynamic tool '" + call.request.name +
                                  "' has no registry entry"));
        }
        pike::Result<std::string> result = call.dynamic->handler(call.request);
        if (!result.has_value()) {
          return FailOutcome(call.request, std::move(result.error()));
        }
        return OkOutcome(call.request, std::move(*result));
      }
      switch (call.spec->kind) {
        case ToolKind::kReadFile:
          return ExecuteReadFile(call.request, std::get<ReadFileArgs>(call.args),
                                 call.resolved_path,
                                 impl_->config.max_read_bytes);
        case ToolKind::kWriteFile:
          return ExecuteWriteFile(call.request,
                                  std::get<WriteFileArgs>(call.args),
                                  call.resolved_path);
        case ToolKind::kEditFile:
          return ExecuteEditFile(call.request, std::get<EditFileArgs>(call.args),
                                 call.resolved_path,
                                 impl_->config.max_read_bytes);
        case ToolKind::kBash:
          return ExecuteBash(call.request, std::get<BashArgs>(call.args),
                             impl_->config, impl_->procs, impl_->loop);
      }
      return FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"));
    }();
    if (impl_->config.observer) {
      impl_->config.observer(call.request,
                             ToolPipeline::ExecutionPhase::kFinished);
    }
    return outcome;
  };
  for (const Step& step : schedule) {
    if (step.kind == StepKind::kReadGroup) {
      std::vector<std::size_t> group;
      group.reserve(step.end - step.begin);
      for (std::size_t i = step.begin; i < step.end; ++i) {
        group.push_back(i);
      }
      ExecuteReadGroup(impl_->loop, impl_->config, validated, group, outcomes);
    } else {
      outcomes[step.begin] = execute_one(*validated[step.begin]);
    }
  }
  return outcomes;
}

}  // namespace pike::tools
