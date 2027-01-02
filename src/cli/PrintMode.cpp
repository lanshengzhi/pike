#include "pike/cli/PrintMode.hpp"

#include "CliUtils.hpp"
#include "StdoutLineWriter.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <functional>
#include <limits>
#include <memory>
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

void PrintHookMessages(const pike::session::HookCompleted& hook) {
  for (const auto& entry : hook.entries) {
    if (entry.kind == "warning" || entry.kind == "error" ||
        entry.kind == "system_message") {
      detail::EmitErr(entry.text);
    }
  }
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
    pike::session::SubmitPrompt cmd{
        .prompt = options.prompts[i],
        .literal_text = i == 0 && options.literal_first_prompt};
    if (i == 0 && !options.initial_attachments.empty()) {
      cmd.attachments = options.initial_attachments;
    }
    std::optional<pike::Error> admission_error;
    channel.SubmitPromptAsync(std::move(cmd), [&](pike::Status admitted) {
      if (!admitted) {
        admission_error = std::move(admitted.error());
        channel.Loop().Complete(run_done_op);
      }
    });
    if (!current.finished && !admission_error) {
      if (const auto pumped = channel.Loop().RunUntil(
              run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
          !pumped) {
        (void)channel.Submit(
            pike::session::InterruptRun{.clear_user_queue = true});
        detail::EmitErr(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (admission_error) {
      detail::EmitErr(pike::FormatError(*admission_error));
      return 1;
    }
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
    if (current.outcome == pike::session::RunOutcome::kTruncated) break;
  }
  return 0;
}

}  // namespace print_detail

Result<std::string> ReadPipedStdin() {
  return detail::ReadAllFromFd(STDIN_FILENO, "stdin");
}

Result<BuiltPrompts> BuildPrintInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content) {
  if (!pike::frontend::HasFileArguments(positionals)) {
    return pike::frontend::BuildPromptInput(positionals, stdin_content, {});
  }
  pike::EventLoop loop;
  PIKE_ASSIGN_OR_RETURN(auto pool, pike::OffloadPool::Create(loop, 1));
  std::optional<Result<BuiltPrompts>> built;
  auto load =
      [args = std::vector<std::string>{positionals.begin(), positionals.end()},
       input = std::string{stdin_content}] {
        return pike::frontend::BuildPromptInput(args, input, {});
      };
  auto op = pike::StartTask(
      loop, pool->RunOwned(std::move(load), {}),
      [&](Result<BuiltPrompts> result) { built = std::move(result); });
  if (!built) {
    auto wait =
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::hours{24});
    if (!wait) {
      op.Cancel();
      return std::unexpected(wait.error());
    }
  }
  if (!built)
    return Fail(ErrorCode::kInternal,
                "prompt preparation ended without a result");
  return std::move(*built);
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
  auto ch_res = pike::frontend::SessionChannel::Open(
      std::move(runtime_opts), [](std::string_view name, std::string_view url) {
        detail::EmitErr(
            pike::StrCat({"MCP server '", name,
                          "' requires OAuth authorization; open:\n", url}));
      });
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
                  [&](const pike::session::HookCompleted& p) {
                    if (!json_mode) print_detail::PrintHookMessages(p);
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
