#include "pike/cli/PrintMode.hpp"

#include "CliUtils.hpp"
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
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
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

void IgnoreSigpipe() noexcept { (void)::signal(SIGPIPE, SIG_IGN); }

pike::Status EnableNonBlockingFd(int fd, std::string_view label) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_GETFL) failed: ",
                                    std::strerror(errno)}));
  }
  if ((flags & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_SETFL) failed: ",
                                    std::strerror(errno)}));
  }
  return pike::Ok();
}

class PrintLineWriter {
 public:
  PrintLineWriter(pike::EventLoop& loop, int fd,
                  std::function<void()> on_drained,
                  std::function<void(std::string_view)> on_error)
      : loop_(loop),
        fd_(fd),
        on_drained_(std::move(on_drained)),
        on_error_(std::move(on_error)) {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
      failed_ = true;
      init_error_ =
          std::string{"fstat(stdout) failed: "} + std::strerror(errno);
      return;
    }
    if (!S_ISREG(st.st_mode)) {
      if (const auto nb = EnableNonBlockingFd(fd_, "stdout"); !nb.has_value()) {
        failed_ = true;
        init_error_ = nb.error().message;
      }
    }
  }

  ~PrintLineWriter() { Disarm(); }
  PrintLineWriter(const PrintLineWriter&) = delete;
  PrintLineWriter& operator=(const PrintLineWriter&) = delete;
  PrintLineWriter(PrintLineWriter&&) = delete;
  PrintLineWriter& operator=(PrintLineWriter&&) = delete;

  [[nodiscard]] bool Failed() const noexcept { return failed_; }
  [[nodiscard]] const std::string& InitError() const noexcept {
    return init_error_;
  }
  [[nodiscard]] bool HasPending() const noexcept {
    return framer_.HasPendingWrite();
  }

  void WriteLine(std::string_view line) {
    if (failed_) return;
    if (const auto st = framer_.EnqueueLine(line); !st.has_value()) {
      Fail(st.error().message);
      return;
    }
    Flush();
  }

  void Flush() {
    if (failed_ || !framer_.HasPendingWrite()) return;
    const auto res = framer_.FlushToFd(fd_);
    if (!res.has_value()) {
      Fail(res.error().message);
      return;
    }
    if (*res) {
      Disarm();
      if (on_drained_) {
        auto cb = on_drained_;
        cb();
      }
      return;
    }
    if (!armed_) {
      const auto reg = loop_.RegisterFd(fd_, EPOLLOUT | EPOLLERR | EPOLLHUP,
                                        [this](std::uint32_t ev) {
                                          if ((ev & EPOLLERR) != 0U) {
                                            Fail("stdout stream error");
                                            return;
                                          }
                                          Flush();
                                        });
      if (!reg.has_value()) {
        Fail(reg.error().message);
        return;
      }
      armed_ = true;
    }
  }

 private:
  void Disarm() noexcept {
    if (armed_) {
      (void)loop_.RemoveFd(fd_);
      armed_ = false;
    }
  }

  void Fail(std::string_view msg) {
    failed_ = true;
    framer_.ClearOutbound();
    Disarm();
    if (on_error_) {
      auto cb = on_error_;
      cb(msg);
    }
  }

  pike::EventLoop& loop_;
  int fd_{-1};
  pike::PipeFramer framer_{pike::PipeFramerLimits{
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
  }};
  bool armed_{false};
  bool failed_{false};
  std::string init_error_{};
  std::function<void()> on_drained_{};
  std::function<void(std::string_view)> on_error_{};
};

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
    if (i == 0 && !options.initial_images.empty()) {
      cmd.images = options.initial_images;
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
    auto content = pike::ReadFileToString(pike::config::ExpandTilde(path));
    if (!content) {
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
             !built.initial_images.empty()) {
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
  runtime_opts.allow_interactions = false;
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
  print_detail::IgnoreSigpipe();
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
  std::unique_ptr<print_detail::PrintLineWriter> writer;
  if (json_mode) {
    writer = std::make_unique<print_detail::PrintLineWriter>(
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
