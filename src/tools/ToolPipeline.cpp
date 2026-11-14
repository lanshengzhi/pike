#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/support/ProcDriver.hpp>

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits.h>
#include <optional>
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

// ---- Argument structs (glaze-tolerant: unknown keys ignored) ----------------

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
  const auto ec =
      glz::read<glz::opts{.error_on_unknown_keys = false}>(parsed, arguments);
  if (ec) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool} + ": arguments are not valid JSON for the tool schema: " +
                          glz::format_error(ec, arguments));
  }
  return parsed;
}

// ---- Filesystem helpers ------------------------------------------------------

// Lexically normalize an absolute path, resolving "." and ".." components
// without touching the filesystem. ".." at the root is dropped, so the
// result never escapes the filesystem root.
std::string LexicalNormalize(std::string_view absolute) {
  std::vector<std::string_view> components;
  std::size_t pos = 0;
  while (pos <= absolute.size()) {
    const std::size_t slash = absolute.find('/', pos);
    const std::size_t end = slash == std::string_view::npos ? absolute.size() : slash;
    const std::string_view component = absolute.substr(pos, end - pos);
    if (!component.empty() && component != ".") {
      if (component == "..") {
        if (!components.empty()) {
          components.pop_back();
        }
      } else {
        components.push_back(component);
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1;
  }
  std::string normalized = "/";
  for (std::size_t i = 0; i < components.size(); ++i) {
    if (i != 0) {
      normalized += '/';
    }
    normalized += components[i];
  }
  return normalized;
}

pike::Result<std::string> ReadWholeFile(const std::string& path, std::size_t max_bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + path + "': " + std::strerror(errno));
  }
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

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec;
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

ToolOutcome ExecuteReadFile(const ToolCallRequest& request, const ReadFileArgs& args,
                            const std::string& resolved, std::size_t max_read_bytes) {
  auto data = ReadWholeFile(resolved, max_read_bytes);
  if (!data.has_value()) {
    return FailOutcome(request, std::move(data.error()));
  }

  // Locate line boundaries: line i starts at offsets[i]; a line's slice runs
  // up to and including its terminating newline when one exists.
  std::vector<std::size_t> starts;
  starts.push_back(0);
  for (std::size_t i = 0; i < data->size(); ++i) {
    if ((*data)[i] == '\n' && i + 1 < data->size()) {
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
    const std::size_t newline = data->find('\n', starts[last_line]);
    const std::size_t end =
        newline == std::string::npos ? data->size() : newline + 1;
    selected = data->substr(begin, end - begin);
  }
  return OkOutcome(request, std::move(selected));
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

  // Resolve a tool-supplied path against the workspace and verify it stays
  // inside. Authorize stage.
  pike::Result<std::string> ResolveInWorkspace(const std::string& path) const {
    std::string candidate;
    if (!path.empty() && path.front() == '/') {
      candidate = LexicalNormalize(path);
    } else {
      candidate = LexicalNormalize(config.workspace_root + "/" + path);
    }
    const std::string& root = config.workspace_root;
    if (candidate != root && candidate.compare(0, root.size() + 1, root + "/") != 0) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "path '" + path + "' escapes the workspace root");
    }
    return candidate;
  }

  // Validate one call: parse arguments and check schema constraints.
  pike::Result<ValidatedCall> Validate(const ToolCallRequest& call) const {
    const ToolSpec* spec = FindTool(call.name);
    if (spec == nullptr) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "unknown tool '" + call.name + "'");
    }
    ValidatedCall validated{.request = call, .spec = spec, .args = ReadFileArgs{}};
    switch (spec->kind) {
      case ToolKind::kReadFile: {
        PIKE_ASSIGN_OR_RETURN(auto args, (ParseArguments<ReadFileArgs>(call.name, call.arguments)));
        if (args.path.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: path must be a non-empty string");
        }
        if (args.offset.has_value() && *args.offset == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: offset must be >= 1");
        }
        if (args.limit.has_value() && *args.limit == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_file: limit must be >= 1");
        }
        validated.args = std::move(args);
        break;
      }
      case ToolKind::kWriteFile: {
        PIKE_ASSIGN_OR_RETURN(auto args, (ParseArguments<WriteFileArgs>(call.name, call.arguments)));
        if (args.path.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "write_file: path must be a non-empty string");
        }
        validated.args = std::move(args);
        break;
      }
      case ToolKind::kEditFile: {
        PIKE_ASSIGN_OR_RETURN(auto args, (ParseArguments<EditFileArgs>(call.name, call.arguments)));
        if (args.path.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_file: path must be a non-empty string");
        }
        if (args.old_text.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_file: old_text must be non-empty");
        }
        validated.args = std::move(args);
        break;
      }
      case ToolKind::kBash: {
        PIKE_ASSIGN_OR_RETURN(auto args, (ParseArguments<BashArgs>(call.name, call.arguments)));
        if (args.command.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "bash: command must be a non-empty string");
        }
        if (args.timeout_ms.has_value() && *args.timeout_ms == 0) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "bash: timeout_ms must be >= 1");
        }
        validated.args = std::move(args);
        break;
      }
    }
    return validated;
  }

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  std::optional<pike::Error> config_error;
};

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

ToolPipeline::~ToolPipeline() = default;

std::vector<pike::ai::ToolSchema> ToolPipeline::ToolSchemas() const {
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(std::size(kToolSpecs));
  for (const ToolSpec& spec : kToolSpecs) {
    schemas.push_back(pike::ai::ToolSchema{
        .name = std::string{spec.name},
        .description = std::string{spec.description},
        .parameters_json = std::string{spec.parameters_schema},
    });
  }
  return schemas;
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
    if (checked->spec->kind != ToolKind::kBash) {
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
    if (validated[i]->spec->read_only) {
      const std::size_t begin = i;
      while (i < calls.size() && validated[i].has_value() &&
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
    switch (call.spec->kind) {
      case ToolKind::kReadFile:
        return ExecuteReadFile(call.request, std::get<ReadFileArgs>(call.args),
                               call.resolved_path, impl_->config.max_read_bytes);
      case ToolKind::kWriteFile:
        return ExecuteWriteFile(call.request, std::get<WriteFileArgs>(call.args),
                                call.resolved_path);
      case ToolKind::kEditFile:
        return ExecuteEditFile(call.request, std::get<EditFileArgs>(call.args),
                               call.resolved_path, impl_->config.max_read_bytes);
      case ToolKind::kBash:
        return ExecuteBash(call.request, std::get<BashArgs>(call.args),
                           impl_->config, impl_->procs, impl_->loop);
    }
    return FailOutcome(call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                                     "unreachable tool kind"));
  };
  for (const Step& step : schedule) {
    if (step.kind == StepKind::kReadGroup) {
      for (std::size_t i = step.begin; i < step.end; ++i) {
        outcomes[i] = execute_one(*validated[i]);
      }
    } else {
      outcomes[step.begin] = execute_one(*validated[step.begin]);
    }
  }
  return outcomes;
}

}  // namespace pike::tools
