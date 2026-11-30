#include "pike/cli/PrintMode.hpp"

#include "HeadlessRuntime.hpp"
#include "JsonEventStream.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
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
  auto content = pike::ReadFileToString(open_path);
  if (!content.has_value()) {
    return Fail(ErrorCode::kIoError, "cannot read @file '" + display_path +
                                         "': " + content.error().message);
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
  std::array<char, 8192> buffer{};
  while (true) {
    const ssize_t read = ::read(STDIN_FILENO, buffer.data(), buffer.size());
    if (read > 0) {
      content.append(buffer.data(), static_cast<std::size_t>(read));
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
            std::is_same_v<T, pike::session::BackgroundJobStarted> ||
            std::is_same_v<T, pike::session::BackgroundJobFinished> ||
            std::is_same_v<T, pike::session::UserBashOutputDelta> ||
            std::is_same_v<T, pike::session::UserBashFinished> ||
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
            std::is_same_v<T, pike::session::SessionClosed>) {
          // Handled by JsonEventEmitter when json_mode is active.
        } else {
          static_assert(false, "unhandled read model patch");
        }
      },
      patch.payload);
}

bool ReportPrintRunOutcome(const PrintRunView& current,
                           const pike::frontend::SessionChannel& channel) {
  if (!current.finished) {
    detail::WriteStderrLine(
        "Error[Internal]: prompt run finished without RunFinished");
    return false;
  }
  if (current.outcome == pike::session::RunOutcome::kAborted) {
    detail::WriteStderrLine(current.outcome_detail.empty()
                                ? std::string{"Request aborted"}
                                : current.outcome_detail);
    return false;
  }
  if (current.outcome == pike::session::RunOutcome::kError) {
    if (const auto err = channel.LastRunError(); err.has_value()) {
      detail::WriteStderrLine(pike::FormatError(*err));
      return false;
    }
    detail::WriteStderrLine("Error[" + current.error_code +
                            "]: " + current.outcome_detail);
    return false;
  }
  return true;
}

int RunPrintOverChannel(pike::frontend::SessionChannel& channel,
                        const PrintOptions& options) {
  detail::IgnoreSigpipe();
  for (const std::string& diag : channel.StartupDiagnostics()) {
    detail::WriteStderrLine("Warning: " + diag);
  }
  for (const pike::session::ReadResourceDiagnostic& diag :
       channel.Snapshot().resources.diagnostics) {
    if (diag.scope == "compaction" && !diag.message.empty()) {
      detail::WriteStderrLine("Warning: " + diag.message);
    }
  }

  const bool json_mode = options.output_mode == PrintOutputMode::kJson;
  detail::JsonEventEmitter json_emitter;
  bool write_failed = false;
  pike::OpId drain_op{0};
  std::unique_ptr<detail::ReactorLineWriter> json_writer;
  if (json_mode) {
    json_writer = std::make_unique<detail::ReactorLineWriter>(
        channel.Loop(), STDOUT_FILENO,
        [&channel, &drain_op]() {
          if (drain_op != 0) {
            channel.Loop().Complete(drain_op);
          }
        },
        [&channel, &write_failed, &drain_op](std::string_view err_msg) {
          write_failed = true;
          detail::WriteStderrLine("Error: failed to write stdout: " +
                                  std::string{err_msg});
          if (drain_op != 0) {
            channel.Loop().Complete(drain_op);
          }
        });
    if (json_writer->Failed()) {
      detail::WriteStderrLine("Error: failed to initialize stdout: " +
                              json_writer->InitError());
      return 1;
    }
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    if (snap.persisted) {
      json_writer->WriteLine(pike::session::EncodeSessionHeaderJson(
          snap.session_id, snap.session_timestamp, snap.cwd,
          snap.parent_session));
      if (write_failed) {
        return 1;
      }
    }
  }

  PrintRunView current;
  pike::OpId run_done_op{0};
  [[maybe_unused]] auto stream = channel.Subscribe(
      [&current, &run_done_op, &channel, &json_emitter, &json_writer,
       &write_failed, json_mode](const pike::session::ReadModelEvent& event) {
        if (json_mode && !write_failed) {
          std::vector<std::string> lines;
          json_emitter.OnEvent(event, channel.Snapshot(), lines,
                               channel.ProviderStatuses());
          for (const std::string& line : lines) {
            json_writer->WriteLine(line);
            if (write_failed) {
              break;
            }
          }
        }
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event)) {
          ApplyPrintPatch(*patch, current, run_done_op, channel.Loop());
        }
      });

  PrintRunView final_view;
  for (std::size_t i = 0; i < options.prompts.size(); ++i) {
    current = PrintRunView{};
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
      detail::WriteStderrLine(pike::FormatError(admitted.error()));
      return 1;
    }
    if (!current.finished) {
      const pike::Status pumped = channel.Loop().RunUntil(
          run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
      if (!pumped.has_value()) {
        detail::WriteStderrLine(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (!ReportPrintRunOutcome(current, channel)) {
      return 1;
    }
    if (write_failed) {
      return 1;
    }
    final_view = current;
  }

  if (json_mode) {
    if (json_writer->HasPending() && !write_failed) {
      drain_op = channel.Loop().CreateOp();
      const pike::Status drained = channel.Loop().RunUntil(
          drain_op, pike::EventLoop::Now() + std::chrono::seconds{30});
      drain_op = 0;
      if (!drained.has_value()) {
        detail::WriteStderrLine(pike::FormatError(drained.error()));
        return 1;
      }
    }
    if (write_failed) {
      return 1;
    }
    return final_view.finish_reason == pike::ai::FinishReason::kLength ? 1 : 0;
  }

  if (!final_view.final_text.empty()) {
    std::fwrite(final_view.final_text.data(), 1, final_view.final_text.size(),
                stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
  if (final_view.finish_reason == pike::ai::FinishReason::kLength) {
    detail::WriteStderrLine(
        "Warning: response truncated: the model reached its output token "
        "limit (finish reason: length)");
    return 1;
  }
  return 0;
}

}  // namespace

int RunPrintMode(const PrintOptions& options) {
  if (options.prompts.empty()) {
    detail::WriteStderrLine("Error: no prompt provided");
    return 2;
  }

  auto runtime = detail::OpenHeadlessRuntime(options.runtime);
  if (!runtime.has_value()) {
    detail::WriteStderrLine(pike::FormatError(runtime.error()));
    return 2;
  }

  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime);
  return RunPrintOverChannel(*channel, options);
}

}  // namespace pike::cli
