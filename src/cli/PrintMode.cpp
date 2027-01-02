#include "pike/cli/PrintMode.hpp"

#include "CliUtils.hpp"
#include "StdoutLineWriter.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"
#include "pike/tools/McpHost.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace print_detail {

void AppendLineBreak(std::string& text) {
  if (!text.empty() && text.back() != '\n') text.push_back('\n');
}

struct PrintRunView {
  std::string final_text{}, error_code{}, outcome_detail{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
  bool finished{false};
};

int RunPrintPromptBatch(pike::frontend::SessionChannel& channel,
                        const PrintOptions& options, PrintRunView& current,
                        PrintRunView& final_view, pike::OpId& run_done_op,
                        const bool& write_failed) {
  for (std::size_t i = 0; i < options.prompts.size(); ++i) {
    current = {};
    run_done_op = channel.Loop().CreateOp();
    pike::session::SubmitPrompt cmd{.prompt = options.prompts[i]};
    if (i == 0 && !options.initial_attachments.empty()) {
      cmd.attachments = options.initial_attachments;
    }
    if (const auto admitted =
            channel.Submit(pike::session::SessionCommand{std::move(cmd)});
        !admitted) {
      channel.Loop().Complete(run_done_op);
      run_done_op = 0;
      detail::EmitErr(pike::FormatError(admitted.error()));
      return 1;
    }
    if (!current.finished) {
      if (const auto pumped = channel.Loop().RunUntil(
              run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
          !pumped) {
        detail::EmitErr(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (!current.finished) {
      detail::EmitErr(
          "Error[Internal]: prompt run finished without RunFinished");
      return 1;
    }
    if (current.outcome == pike::session::RunOutcome::kAborted) {
      detail::EmitErr(current.outcome_detail.empty()
                          ? std::string_view{"Request aborted"}
                          : std::string_view{current.outcome_detail});
      return 1;
    }
    if (current.outcome == pike::session::RunOutcome::kError) {
      if (const auto err = channel.LastRunError()) {
        detail::EmitErr(pike::FormatError(*err));
      } else {
        detail::EmitErr(pike::StrCat(
            {"Error[", current.error_code, "]: ", current.outcome_detail}));
      }
      return 1;
    }
    if (write_failed) return 1;
    final_view = current;
  }
  return 0;
}

}  // namespace print_detail

Result<std::string> ReadPipedStdin() {
  return detail::ReadAllFromFd(STDIN_FILENO, "stdin");
}

Result<BuiltPrompts> BuildPrintInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content) {
  std::vector<std::string> messages, file_paths;
  for (const auto& pos : positionals) {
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
  if (const auto s = pike::TrimAscii(stdin_content); !s.empty()) {
    first_prompt.append(s);
    print_detail::AppendLineBreak(first_prompt);
  }

  for (const auto& path : file_paths) {
    const std::string resolved_path = pike::config::ResolvePath(path);
    auto content = pike::ReadFileToString(resolved_path);
    if (!content) {
      return Fail(ErrorCode::kIoError, "cannot read @file '" + path +
                                           "': " + content.error().message);
    }
    if (content->empty()) continue;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(content->data()),
        content->size());
    if (const auto mime = pike::DetectSupportedMediaMimeType(bytes)) {
      const std::string filename =
          std::filesystem::path{resolved_path}.filename().string();
      built.initial_attachments.push_back(pike::AttachmentInput{
          .path = resolved_path,
          .mime_type = mime,
          .filename = filename.empty() ? path : filename,
      });
      if (*mime == "application/pdf") {
        const auto pages = pike::EstimatePdfPageCount(bytes);
        first_prompt += pike::StrCat(
            {"<file name=\"", path, "\">",
             pages ? pike::StrCat({"[PDF pages: ", std::to_string(*pages), "]"})
                   : std::string{"[PDF attachment]"},
             "</file>\n"});
      } else {
        const auto dims = pike::ParseImageDimensions(bytes, *mime);
        first_prompt += pike::StrCat(
            {"<file name=\"", path, "\">",
             dims ? pike::StrCat(
                        {"[Image dimensions: ", std::to_string(dims->width),
                         "x", std::to_string(dims->height), "]"})
                  : std::string{},
             "</file>\n"});
      }
      continue;
    }
    first_prompt += pike::StrCat(
        {"<file name=\"", path, "\">\n", pike::StripUtf8BomView(*content)});
    print_detail::AppendLineBreak(first_prompt);
    first_prompt += "</file>\n";
  }

  if (!messages.empty()) {
    print_detail::AppendLineBreak(first_prompt);
    first_prompt += messages.front();
    built.prompts.push_back(std::move(first_prompt));
    for (std::size_t i = 1; i < messages.size(); ++i) {
      built.prompts.push_back(std::move(messages[i]));
    }
  } else if (pike::HasNonWhitespace(first_prompt) ||
             !built.initial_attachments.empty()) {
    built.prompts.push_back(std::move(first_prompt));
  }
  return built;
}

int RunPrintMode(const PrintOptions& options) {
  if (options.prompts.empty()) {
    detail::EmitErr("Error: no prompt provided");
    return 2;
  }
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);
  pike::frontend::SessionChannel::Options runtime_opts = options.runtime;
  runtime_opts.prepare_exec_catalog = true;
  // Batch CLI runs (`-p`, `--mode json`) have no interactive operator loop and
  // must fail closed if an `ask` policy rule fires.
  runtime_opts.spec.allow_interactions = false;
  auto ch_res = pike::frontend::SessionChannel::Open(std::move(runtime_opts));
  if (!ch_res) {
    detail::EmitErr(pike::FormatError(ch_res.error()));
    return 2;
  }
  auto& channel = **ch_res;
  detail::IgnoreSigpipe();
  for (const auto& d : channel.StartupDiagnostics())
    detail::EmitErr("Warning: " + d);
  for (const auto& d : channel.Snapshot().resources.diagnostics) {
    if (d.scope == "compaction" && !d.message.empty()) {
      detail::EmitErr("Warning: " + d.message);
    }
  }

  const bool json_mode = options.output_mode == PrintOutputMode::kJson;
  bool write_failed = false;
  pike::OpId drain_op{0};
  std::unique_ptr<detail::StdoutLineWriter> writer;
  if (json_mode) {
    writer = std::make_unique<detail::StdoutLineWriter>(
        channel.Loop(), STDOUT_FILENO,
        [&]() {
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        },
        [&](std::string_view msg) {
          write_failed = true;
          detail::EmitErr("Error: failed to write stdout: " + std::string{msg});
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        });
    if (writer->Failed()) {
      detail::EmitErr("Error: failed to initialize stdout: " +
                      writer->InitError());
      return 1;
    }
  }

  std::set<std::string> reported_auth;
  auto report_auth = [&](const auto& servers) {
    for (const auto& server : servers) {
      if (server.state == pike::tools::McpServerState::kNeedsAuth &&
          reported_auth.insert(server.name).second) {
        detail::EmitErr("MCP server '" + server.name +
                        "' requires authentication");
      }
    }
  };
  print_detail::PrintRunView current, final_view;
  pike::OpId run_done_op{0};
  [[maybe_unused]] auto sub =
      channel.Subscribe([&](const pike::session::ReadModelEvent& event) {
        if (json_mode && !write_failed) {
          if (const auto* base =
                  std::get_if<pike::session::ReadModelBase>(&event)) {
            writer->WriteLine(EncodeHostSnapshotEvent(
                *base, pike::frontend::HistoryProjection::kFull));
          } else if (const auto* patch =
                         std::get_if<pike::session::ReadModelPatch>(&event)) {
            writer->WriteLine(EncodeHostPatchEvent(*patch));
          }
        }
        if (!json_mode) {
          if (const auto* base =
                  std::get_if<pike::session::ReadModelBase>(&event)) {
            report_auth(base->mcp_servers);
          }
        }
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event)) {
          std::visit(
              pike::Overloaded{
                  [&](const pike::session::PromptAdmitted&) { current = {}; },
                  [&](const pike::session::RecordAppended& p) {
                    if (const auto* a =
                            std::get_if<pike::session::AssistantTurnRecord>(
                                &p.record)) {
                      current.final_text = a->text;
                    }
                  },
                  [&](const pike::session::McpStateUpdated& p) {
                    if (!json_mode) report_auth(p.servers);
                  },
                  [&](const pike::session::RunFinished& p) {
                    current.finish_reason = p.finish_reason;
                    current.outcome = p.outcome;
                    current.error_code = p.error_code;
                    current.outcome_detail = p.error_message;
                    current.finished = true;
                    if (run_done_op != 0) channel.Loop().Complete(run_done_op);
                  },
                  [](const auto&) {},
              },
              patch->payload);
        }
      });

  if (const int rc = print_detail::RunPrintPromptBatch(
          channel, options, current, final_view, run_done_op, write_failed);
      rc != 0) {
    return rc;
  }

  if (json_mode) {
    if (writer->HasPending() && !write_failed) {
      drain_op = channel.Loop().CreateOp();
      const auto drained = channel.Loop().RunUntil(
          drain_op, pike::EventLoop::Now() + std::chrono::seconds{30});
      drain_op = 0;
      if (!drained) {
        detail::EmitErr(pike::FormatError(drained.error()));
        return 1;
      }
    }
    return (write_failed ||
            final_view.finish_reason == pike::ai::FinishReason::kLength)
               ? 1
               : 0;
  }
  if (!final_view.final_text.empty()) {
    detail::EmitOut(final_view.final_text);
    std::fflush(stdout);
  }
  if (final_view.finish_reason == pike::ai::FinishReason::kLength) {
    detail::EmitErr(
        "Warning: response truncated: the model reached its output token "
        "limit (finish reason: length)");
    return 1;
  }
  return 0;
}

}  // namespace pike::cli
