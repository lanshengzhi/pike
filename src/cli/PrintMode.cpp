#include "pike/cli/PrintMode.hpp"

#include "HeadlessRuntime.hpp"
#include "JsonEventStream.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <chrono>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

void AppendLineBreak(std::string& text) {
  if (!text.empty() && text.back() != '\n') text.push_back('\n');
}

struct PrintRunView {
  std::string final_text{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
  std::string error_code{};
  std::string outcome_detail{};
  bool finished{false};
};

bool ReportOutcome(const PrintRunView& cur,
                   const pike::frontend::SessionChannel& channel) {
  if (!cur.finished) {
    detail::WriteStderrLine(
        "Error[Internal]: prompt run finished without RunFinished");
    return false;
  }
  if (cur.outcome == pike::session::RunOutcome::kAborted) {
    detail::WriteStderrLine(cur.outcome_detail.empty()
                                ? std::string_view{"Request aborted"}
                                : std::string_view{cur.outcome_detail});
    return false;
  }
  if (cur.outcome == pike::session::RunOutcome::kError) {
    if (const auto err = channel.LastRunError(); err.has_value()) {
      detail::WriteStderrLine(pike::FormatError(*err));
    } else {
      detail::WriteStderrLine(
          pike::StrCat({"Error[", cur.error_code, "]: ", cur.outcome_detail}));
    }
    return false;
  }
  return true;
}

void ApplyPrintPatch(const pike::session::ReadModelPatch& patch,
                     PrintRunView& current, pike::OpId run_done_op,
                     pike::EventLoop& loop) {
  std::visit(
      pike::Overloaded{
          [&](const pike::session::PromptAdmitted&) { current = {}; },
          [&](const pike::session::RecordAppended& p) {
            if (const auto* a = std::get_if<pike::session::AssistantTurnRecord>(
                    &p.record)) {
              current.final_text = a->text;
            }
          },
          [&](const pike::session::RunFinished& p) {
            current.finish_reason = p.finish_reason;
            current.outcome = p.outcome;
            current.error_code = p.error_code;
            current.outcome_detail = p.error_message;
            current.finished = true;
            if (run_done_op != 0) loop.Complete(run_done_op);
          },
          [](const auto&) {},
      },
      patch.payload);
}

int RunPrintOverChannel(pike::frontend::SessionChannel& channel,
                        const PrintOptions& options) {
  detail::IgnoreSigpipe();
  for (const std::string& diag : channel.StartupDiagnostics()) {
    detail::WriteStderrLine("Warning: " + diag);
  }
  for (const auto& diag : channel.Snapshot().resources.diagnostics) {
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
        [&]() {
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        },
        [&](std::string_view err_msg) {
          write_failed = true;
          detail::WriteStderrLine("Error: failed to write stdout: " +
                                  std::string{err_msg});
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        });
    if (json_writer->Failed()) {
      detail::WriteStderrLine("Error: failed to initialize stdout: " +
                              json_writer->InitError());
      return 1;
    }
    const auto& snap = channel.Snapshot();
    if (snap.persisted) {
      json_writer->WriteLine(pike::session::EncodeSessionHeaderJson(
          snap.session_id, snap.session_timestamp, snap.cwd,
          snap.parent_session));
      if (write_failed) return 1;
    }
  }

  PrintRunView current;
  pike::OpId run_done_op{0};
  [[maybe_unused]] auto stream =
      channel.Subscribe([&](const pike::session::ReadModelEvent& event) {
        if (json_mode && !write_failed) {
          std::vector<std::string> lines;
          json_emitter.OnEvent(event, channel.Snapshot(), lines,
                               channel.Models().Catalog());
          for (const std::string& line : lines) {
            json_writer->WriteLine(line);
            if (write_failed) break;
          }
        }
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event)) {
          ApplyPrintPatch(*patch, current, run_done_op, channel.Loop());
        }
      });

  PrintRunView final_view;
  for (std::size_t i = 0; i < options.prompts.size(); ++i) {
    current = {};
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
      if (const pike::Status pumped = channel.Loop().RunUntil(
              run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
          !pumped.has_value()) {
        detail::WriteStderrLine(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (!ReportOutcome(current, channel) || write_failed) return 1;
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
    if (write_failed) return 1;
    return final_view.finish_reason == pike::ai::FinishReason::kLength ? 1 : 0;
  }

  if (!final_view.final_text.empty()) {
    detail::EmitOut(final_view.final_text);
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

Result<std::string> ReadPipedStdin() {
  return detail::ReadAllFromFd(STDIN_FILENO, "stdin");
}

Result<BuiltPrompts> BuildPrintInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content) {
  std::vector<std::string> messages, file_paths;
  for (const std::string& pos : positionals) {
    if (!pike::HasNonWhitespace(pos)) continue;
    if (pos.front() == '@') {
      if (pos.size() == 1) {
        return Fail(ErrorCode::kInvalidArgument,
                    "empty @file argument; expected @path");
      }
      file_paths.push_back(pos.substr(1));
    } else {
      messages.push_back(pos);
    }
  }

  BuiltPrompts built;
  std::string first_prompt;
  if (const std::string_view s = pike::TrimAscii(stdin_content); !s.empty()) {
    first_prompt.append(s);
    AppendLineBreak(first_prompt);
  }

  for (const std::string& path : file_paths) {
    auto content = pike::ReadFileToString(pike::config::ExpandTilde(path));
    if (!content.has_value()) {
      return Fail(ErrorCode::kIoError, "cannot read @file '" + path +
                                           "': " + content.error().message);
    }
    if (content->empty()) continue;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(content->data()),
        content->size());
    if (const auto mime = pike::DetectSupportedImageMimeType(bytes)) {
      built.initial_images.push_back(
          {.data = pike::Base64Encode(bytes), .mime_type = *mime});
      const auto dims = pike::ParseImageDimensions(bytes, *mime);
      first_prompt +=
          pike::StrCat({"<file name=\"", path, "\">",
                        dims ? pike::StrCat({"[Image dimensions: ",
                                             std::to_string(dims->width), "x",
                                             std::to_string(dims->height), "]"})
                             : std::string{},
                        "</file>\n"});
      continue;
    }
    first_prompt += pike::StrCat(
        {"<file name=\"", path, "\">\n", pike::StripUtf8BomView(*content)});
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
  } else if (pike::HasNonWhitespace(first_prompt) ||
             !built.initial_images.empty()) {
    built.prompts.push_back(std::move(first_prompt));
  }
  return built;
}

int RunPrintMode(const PrintOptions& options) {
  if (options.prompts.empty()) {
    detail::WriteStderrLine("Error: no prompt provided");
    return 2;
  }
  auto channel = detail::OpenHeadlessRuntime(options.runtime);
  if (!channel.has_value()) {
    detail::WriteStderrLine(pike::FormatError(channel.error()));
    return 2;
  }
  return RunPrintOverChannel(**channel, options);
}

}  // namespace pike::cli
