#include "pike/cli/PrintMode.hpp"

#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Result.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

void WriteStdoutLine(std::string_view line) {
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

bool HasNonWhitespace(std::string_view text) {
  return text.find_first_not_of(" \t\r\n\v\f") != std::string_view::npos;
}

std::string_view TrimWhitespace(std::string_view text) {
  const std::size_t begin = text.find_first_not_of(" \t\r\n\v\f");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = text.find_last_not_of(" \t\r\n\v\f");
  return text.substr(begin, end - begin + 1);
}

std::string ExpandTilde(const std::string& path) {
  if (path.empty() || path.front() != '~') {
    return path;
  }
  if (path.size() == 1 || path[1] == '/') {
    if (const char* home = std::getenv("HOME");
        home != nullptr && *home != '\0') {
      return std::string{home} + path.substr(1);
    }
  }
  return path;
}

Result<std::string> ReadBinaryFile(const std::string& display_path,
                                   const std::string& open_path) {
  std::FILE* file = std::fopen(open_path.c_str(), "rb");
  if (file == nullptr) {
    return Fail(ErrorCode::kIoError, "cannot read @file '" + display_path +
                                         "': " + std::strerror(errno));
  }
  std::string content;
  char buffer[8192];
  while (const std::size_t read = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, read);
    if (read < sizeof(buffer)) {
      break;
    }
  }
  const bool read_failed = std::ferror(file) != 0;
  const int read_errno = errno;
  std::fclose(file);
  if (read_failed) {
    return Fail(ErrorCode::kIoError, "cannot read @file '" + display_path +
                                         "': " + std::strerror(read_errno));
  }
  return content;
}

void StripUtf8Bom(std::string& text) {
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB &&
      static_cast<unsigned char>(text[2]) == 0xBF) {
    text.erase(0, 3);
  }
}

void AppendLineBreak(std::string& text) {
  if (!text.empty() && text.back() != '\n') {
    text.push_back('\n');
  }
}

}  // namespace

Result<std::string> ReadPipedStdin() {
  std::string content;
  char buffer[8192];
  while (true) {
    const ssize_t read = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (read > 0) {
      content.append(buffer, static_cast<std::size_t>(read));
      continue;
    }
    if (read == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    return Fail(ErrorCode::kIoError,
                std::string{"failed to read stdin: "} + std::strerror(errno));
  }
  return content;
}

Result<BuiltPrompts> BuildPrintInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content) {
  std::vector<std::string> messages;
  std::vector<std::string> file_paths;
  for (const std::string& positional : positionals) {
    if (!HasNonWhitespace(positional)) {
      continue;
    }
    if (positional.front() == '@') {
      const std::string path = positional.substr(1);
      if (path.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "empty @file argument; expected @path");
      }
      file_paths.push_back(path);
    } else {
      messages.push_back(positional);
    }
  }

  BuiltPrompts built;
  std::string first_prompt;
  const std::string_view stdin_text = TrimWhitespace(stdin_content);
  if (!stdin_text.empty()) {
    first_prompt.append(stdin_text.data(), stdin_text.size());
    AppendLineBreak(first_prompt);
  }

  for (const std::string& path : file_paths) {
    const std::string open_path = ExpandTilde(path);
    PIKE_ASSIGN_OR_RETURN(std::string content, ReadBinaryFile(path, open_path));
    if (content.empty()) {
      continue;
    }
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(content.data()), content.size());
    if (const auto mime = pike::DetectSupportedImageMimeType(bytes);
        mime.has_value()) {
      built.initial_images.push_back(pike::ai::ImageBlock{
          .data = pike::Base64Encode(bytes),
          .mime_type = *mime,
      });
      const auto dims = pike::ParseImageDimensions(bytes, *mime);
      first_prompt += "<file name=\"";
      first_prompt += path;
      first_prompt += "\">";
      if (dims.has_value()) {
        first_prompt +=
            std::format("[Image dimensions: {}x{}]", dims->width, dims->height);
      }
      first_prompt += "</file>\n";
      continue;
    }

    StripUtf8Bom(content);
    first_prompt += "<file name=\"";
    first_prompt += path;
    first_prompt += "\">\n";
    first_prompt += content;
    AppendLineBreak(first_prompt);
    first_prompt += "</file>\n";
  }

  if (!messages.empty()) {
    AppendLineBreak(first_prompt);
    first_prompt += messages.front();
    built.prompts.push_back(std::move(first_prompt));
    for (std::size_t i = 1; i < messages.size(); ++i) {
      built.prompts.push_back(std::move(messages[i]));
    }
  } else if (HasNonWhitespace(first_prompt) || !built.initial_images.empty()) {
    built.prompts.push_back(std::move(first_prompt));
  }
  return built;
}

Result<std::vector<std::string>> BuildPrintPrompts(
    std::span<const std::string> positionals, std::string_view stdin_content) {
  PIKE_ASSIGN_OR_RETURN(BuiltPrompts built,
                        BuildPrintInput(positionals, stdin_content));
  return std::move(built.prompts);
}

namespace {

struct PrintRunView {
  std::string final_text{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
  std::string error_code{};
  std::string outcome_detail{};
  bool finished{false};
};

void ApplyPrintPatch(const pike::session::ReadModelPatch& patch,
                     PrintRunView& current, pike::OpId run_done_op,
                     pike::EventLoop& loop) {
  std::visit(
      [&current, run_done_op, &loop](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          current = PrintRunView{};
        } else if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          if (const auto* assistant =
                  std::get_if<pike::session::AssistantTurnRecord>(
                      &payload.record)) {
            current.final_text = assistant->text;
          }
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          current.finish_reason = payload.finish_reason;
          current.outcome = payload.outcome;
          current.error_code = payload.error_code;
          current.outcome_detail = payload.error_message;
          current.finished = true;
          if (run_done_op != 0) {
            loop.Complete(run_done_op);
          }
        } else if constexpr (
            std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
            std::is_same_v<T, pike::session::AssistantTextDelta> ||
            std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
            std::is_same_v<T, pike::session::ToolStarted> ||
            std::is_same_v<T, pike::session::ToolOutputDelta> ||
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::ToolCompleted> ||
            std::is_same_v<T, pike::session::UserBashOutputDelta> ||
            std::is_same_v<T, pike::session::BranchSwitched> ||
            std::is_same_v<T, pike::session::InterruptRequested> ||
            std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::CompactionStarted> ||
            std::is_same_v<T, pike::session::CompactionFinished> ||
            std::is_same_v<T, pike::session::SessionSettingsChanged> ||
            std::is_same_v<T, pike::session::SessionReplaced> ||
            std::is_same_v<T, pike::session::SessionExported> ||
            std::is_same_v<T, pike::session::ResourcesReloaded> ||
            std::is_same_v<T, pike::session::McpStateUpdated> ||
            std::is_same_v<T, pike::session::ApprovalRequested> ||
            std::is_same_v<T, pike::session::ApprovalResolved> ||
            std::is_same_v<T, pike::session::BackgroundProcessesUpdated> ||
            std::is_same_v<T, pike::session::SubagentStateChanged> ||
            std::is_same_v<T, pike::session::WorkspaceRestored> ||
            std::is_same_v<T, pike::session::SessionClosed>) {
          // Projected directly in NDJSON stream when json_mode is active.
        } else {
          static_assert(false, "unhandled read model patch");
        }
      },
      patch.payload);
}

bool ReportPrintRunOutcome(const PrintRunView& current, bool json_mode,
                           pike::frontend::FrontendRuntime* local_runtime,
                           const std::optional<pike::Error>& channel_error) {
  if (!current.finished) {
    WriteStderr("Error[Internal]: prompt run finished without RunFinished");
    return false;
  }
  if (current.outcome == pike::session::RunOutcome::kAborted) {
    if (!json_mode) {
      WriteStderr(current.outcome_detail.empty()
                      ? std::string{"Request aborted"}
                      : current.outcome_detail);
    }
    return false;
  }
  if (current.outcome == pike::session::RunOutcome::kError) {
    if (channel_error.has_value()) {
      WriteStderr(pike::FormatError(*channel_error));
      return false;
    }
    if (!json_mode) {
      if (local_runtime != nullptr) {
        if (const auto err = local_runtime->Session().LastRunError();
            err.has_value()) {
          WriteStderr(pike::FormatError(*err));
          return false;
        }
      }
      WriteStderr("Error[" + current.error_code +
                  "]: " + current.outcome_detail);
    }
    return false;
  }
  return true;
}

int RunPrintOverChannel(pike::frontend::SessionChannel& channel,
                        const PrintOptions& options,
                        pike::frontend::FrontendRuntime* local_runtime) {
  for (const std::string& diag : channel.StartupDiagnostics()) {
    WriteStderr("Warning: " + diag);
  }
  for (const pike::session::ReadResourceDiagnostic& diag :
       channel.Snapshot().resources.diagnostics) {
    if (diag.scope == "compaction" && !diag.message.empty()) {
      WriteStderr("Warning: " + diag.message);
    }
  }

  const bool json_mode = options.output_mode == PrintOutputMode::kJson;
  if (json_mode) {
    WriteStdoutLine(pike::frontend::SerializeReadModelEventJson(
        pike::session::ReadModelEvent{channel.Snapshot()}));
  }

  PrintRunView current;
  std::optional<pike::Error> channel_error;
  pike::OpId run_done_op{0};
  [[maybe_unused]] auto stream = channel.Subscribe(
      [&current, &run_done_op, &loop = channel.Loop(),
       json_mode](const pike::session::ReadModelEvent& event) {
        if (json_mode) {
          WriteStdoutLine(pike::frontend::SerializeReadModelEventJson(event));
        }
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event)) {
          ApplyPrintPatch(*patch, current, run_done_op, loop);
        }
      });
  [[maybe_unused]] auto error_stream = channel.SubscribeErrors(
      [&current, &channel_error, &run_done_op, &loop = channel.Loop()](
          const pike::Error& err, bool /*disconnected*/) {
        if (!current.finished) {
          channel_error = err;
          current.outcome = pike::session::RunOutcome::kError;
          current.error_code = std::string{pike::ErrorCodeName(err.code)};
          current.outcome_detail = err.message;
          current.finished = true;
          if (run_done_op != 0) {
            loop.Complete(run_done_op);
          }
        }
      });

  PrintRunView final_view;
  for (std::size_t i = 0; i < options.prompts.size(); ++i) {
    current = PrintRunView{};
    channel_error.reset();
    run_done_op = channel.Loop().CreateOp();
    pike::session::SubmitPrompt cmd{.prompt = options.prompts[i]};
    if (i == 0 && !options.initial_images.empty()) {
      cmd.images = options.initial_images;
    }
    const auto admitted =
        channel.Submit(pike::session::SessionCommand{std::move(cmd)});
    if (!admitted.has_value()) {
      channel.Loop().Complete(run_done_op);
      run_done_op = 0;
      WriteStderr(pike::FormatError(admitted.error()));
      return 1;
    }
    if (!current.finished) {
      const pike::Status pumped = channel.Loop().RunUntil(
          run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
      if (!pumped.has_value()) {
        WriteStderr(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (!ReportPrintRunOutcome(current, json_mode, local_runtime,
                               channel_error)) {
      return 1;
    }
    final_view = current;
  }

  if (channel.IsRemote()) {
    channel.Disconnect();
  }

  if (json_mode) {
    return final_view.finish_reason == pike::ai::FinishReason::kLength ? 1 : 0;
  }

  if (!final_view.final_text.empty()) {
    std::fwrite(final_view.final_text.data(), 1, final_view.final_text.size(),
                stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
  if (final_view.finish_reason == pike::ai::FinishReason::kLength) {
    WriteStderr(
        "Warning: response truncated: the model reached its output token "
        "limit (finish reason: length)");
    return 1;
  }
  return 0;
}

}  // namespace

int RunPrintMode(const PrintOptions& options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  if (options.prompts.empty()) {
    WriteStderr("Error: no prompt provided");
    return 2;
  }

  if (options.connect_socket.has_value()) {
    pike::EventLoop loop;
    auto remote = pike::frontend::SessionChannel::ConnectUnixSocket(
        loop, *options.connect_socket, options.runtime.session);
    if (!remote.has_value()) {
      WriteStderr(pike::FormatError(remote.error()));
      return 2;
    }
    return RunPrintOverChannel(**remote, options, nullptr);
  }

  pike::frontend::FrontendRuntime::Options rt_opts = options.runtime;
  rt_opts.prepare_exec_catalog = true;
  auto runtime = pike::frontend::FrontendRuntime::Open(
      std::move(rt_opts),
      [](std::string_view server_name, std::string_view url) {
        WriteStderr("MCP server '" + std::string{server_name} +
                    "' requires OAuth authorization; open:\n" +
                    std::string{url});
      });
  if (!runtime.has_value()) {
    WriteStderr(pike::FormatError(runtime.error()));
    return 2;
  }

  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime);
  return RunPrintOverChannel(*channel, options, runtime->get());
}

}  // namespace pike::cli
