#include "pike/cli/PrintMode.hpp"

#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/AppWiring.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

Result<std::string> ReadTextFile(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return Fail(ErrorCode::kIoError,
                "cannot read @file '" + path + "': " + std::strerror(errno));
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
    return Fail(ErrorCode::kIoError, "cannot read @file '" + path +
                                         "': " + std::strerror(read_errno));
  }
  return content;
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

Result<std::vector<std::string>> BuildPrintPrompts(
    std::span<const std::string> positionals, std::string_view stdin_content) {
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

  std::string first_prompt;
  const std::string_view stdin_text = TrimWhitespace(stdin_content);
  if (!stdin_text.empty()) {
    first_prompt.append(stdin_text.data(), stdin_text.size());
    AppendLineBreak(first_prompt);
  }
  for (const std::string& path : file_paths) {
    PIKE_ASSIGN_OR_RETURN(std::string content, ReadTextFile(path));
    // Empty files contribute no text, exactly like an empty prompt part.
    if (content.empty()) {
      continue;
    }
    first_prompt += "<file name=\"";
    first_prompt += path;
    first_prompt += "\">\n";
    first_prompt += content;
    AppendLineBreak(first_prompt);
    first_prompt += "</file>\n";
  }

  std::vector<std::string> prompts;
  if (!messages.empty()) {
    AppendLineBreak(first_prompt);
    first_prompt += messages.front();
    prompts.push_back(std::move(first_prompt));
    for (std::size_t i = 1; i < messages.size(); ++i) {
      prompts.push_back(std::move(messages[i]));
    }
  } else if (HasNonWhitespace(first_prompt)) {
    prompts.push_back(std::move(first_prompt));
  }
  return prompts;
}

int RunPrintMode(const PrintOptions& options) {
  if (options.prompts.empty()) {
    WriteStderr("Error: no prompt provided");
    return 2;
  }

  pike::EventLoop loop;

  // Live providers drive the reactor in-process; the loop and transport
  // must outlive the stream call below.
  auto provider = pike::frontend::BuildProvider(loop);
  if (!provider.has_value()) {
    WriteStderr(pike::FormatError(provider.error()));
    return 2;
  }

  auto workspace = pike::frontend::ResolveWorkspaceRoot();
  if (!workspace.has_value()) {
    WriteStderr(pike::FormatError(workspace.error()));
    return 2;
  }

  // Configured MCP stdio servers launch before the turn starts. Their
  // clients outlive the pipeline so Tool Pipeline handlers never dangle.
  auto mcp_config = pike::tools::LoadMcpConfig();
  if (!mcp_config.has_value()) {
    WriteStderr(pike::FormatError(mcp_config.error()));
    return 2;
  }
  auto mcp = pike::frontend::StartMcpServers(
      loop, provider->transport, *mcp_config,
      [](std::string_view server_name, std::string_view url) {
        WriteStderr("MCP server '" + std::string{server_name} +
                    "' requires OAuth authorization; open:\n" +
                    std::string{url});
      });
  if (!mcp.has_value()) {
    WriteStderr(pike::FormatError(mcp.error()));
    return 2;
  }

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = std::move(*workspace)}};
  const pike::Status registered =
      pike::frontend::RegisterMcpClients(pipeline, *mcp);
  if (!registered.has_value()) {
    WriteStderr(pike::FormatError(registered.error()));
    return 2;
  }

  pike::session::SessionCoordinator::Config coordinator_config;
  coordinator_config.system_prompt =
      pike::frontend::BuildSystemPrompt(pike::frontend::HasMcpTools(*mcp));
  coordinator_config.model = std::move(provider->model);
  // Operational/test knob for the structured retry budget. A value of 0
  // disables automatic backoff retries while keeping compaction recovery.
  if (const char* retries = std::getenv("PIKE_RECOVERY_MAX_RETRIES");
      retries != nullptr && retries[0] != '\0') {
    errno = 0;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(retries, &end, 10);
    if (errno != 0 || end == retries || *end != '\0' || parsed > UINT32_MAX) {
      WriteStderr(
          "Error: PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer");
      return 2;
    }
    coordinator_config.recovery.max_retries =
        static_cast<std::uint32_t>(parsed);
  }

  // Every run owns a durable session opened inside pike_session: a fresh
  // process resumes the persisted branched tree and active cursor, --fork
  // re-points that cursor before the first Base snapshot, and the
  // coordinator owns the journal writer + history (ADR-0004).
  auto coordinator = pike::session::SessionCoordinator::Open(
      loop, *provider->adapter, pipeline, std::move(coordinator_config),
      pike::session::SessionOpenSpec{
          .title = options.prompts.front(),
          .resume_session_id = options.resume_session_id,
          .fork_record_id = options.fork_record_id,
      });
  if (!coordinator.has_value()) {
    WriteStderr(pike::FormatError(coordinator.error()));
    return 2;
  }

  // Print Mode is the first Read Model observer. It deliberately ignores
  // AssistantTextDelta patches: those are turn-local stream fragments and
  // must not leak onto stdout when a later turn produces the real answer.
  // The committed AssistantTurnRecord is the authoritative text, and
  // RunFinished carries the run's three-valued outcome plus the provider's
  // structured finish reason.
  struct RunView {
    std::string final_text{};
    pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
    pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
    std::string outcome_detail{};
    bool finished{false};
  };
  RunView current;
  [[maybe_unused]] auto stream =
      (*coordinator)
          ->Subscribe(0, [&current](
                             const pike::session::ReadModelEvent& event) {
            const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event);
            if (patch == nullptr) {
              return;
            }
            std::visit(
                [&current](const auto& payload) {
                  using T = std::decay_t<decltype(payload)>;
                  if constexpr (std::is_same_v<T,
                                               pike::session::PromptAdmitted>) {
                    current = RunView{};
                  } else if constexpr (std::is_same_v<
                                           T, pike::session::RecordAppended>) {
                    if (const auto* assistant =
                            std::get_if<pike::session::AssistantTurnRecord>(
                                &payload.record)) {
                      current.final_text = assistant->text;
                    }
                  } else if constexpr (std::is_same_v<
                                           T, pike::session::RunFinished>) {
                    current.finish_reason = payload.finish_reason;
                    current.outcome = payload.outcome;
                    current.outcome_detail = payload.error_message;
                    current.finished = true;
                  } else if constexpr (
                      std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
                      std::is_same_v<T, pike::session::AssistantTextDelta> ||
                      std::is_same_v<T,
                                     pike::session::AssistantReasoningDelta> ||
                      std::is_same_v<T, pike::session::ToolStarted> ||
                      std::is_same_v<T, pike::session::ToolOutputDelta> ||
                      std::is_same_v<T, pike::session::ToolPhaseChanged> ||
                      std::is_same_v<T, pike::session::ToolCompleted> ||
                      std::is_same_v<T, pike::session::BranchSwitched> ||
                      std::is_same_v<T, pike::session::InterruptRequested> ||
                      std::is_same_v<T,
                                     pike::session::RecoveryRetryScheduled> ||
                      std::is_same_v<T,
                                     pike::session::RecoveryRetryCountdown> ||
                      std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
                      std::is_same_v<T, pike::session::CompactionStarted> ||
                      std::is_same_v<T, pike::session::SessionClosed>) {
                    // These patches do not affect the final print result.
                  } else {
                    static_assert(kAlwaysFalse<T>,
                                  "unhandled read model patch");
                  }
                },
                patch->payload);
          });

  RunView final_view;
  for (const std::string& prompt : options.prompts) {
    current = RunView{};
    const auto run = (*coordinator)
                         ->Submit(pike::session::SessionCommand{
                             pike::session::SubmitPrompt{.prompt = prompt}});
    if (!run.has_value()) {
      // pi's print mode treats an aborted run like an error for exit
      // purposes (pi modes/print-mode.ts:154): non-zero exit with one stderr
      // line. The aborted line is the outcome's detail, not an Error[..]
      // failure report (ADR-0007).
      if (current.outcome == pike::session::RunOutcome::kAborted) {
        WriteStderr(current.outcome_detail.empty()
                        ? std::string{"Request aborted"}
                        : current.outcome_detail);
      } else {
        WriteStderr(pike::FormatError(run.error()));
      }
      return 1;
    }
    if (!current.finished) {
      WriteStderr("Error[Internal]: prompt run finished without RunFinished");
      return 1;
    }
    final_view = current;
  }

  // Text print emits exactly one final assistant answer after every prompt
  // has run. Diagnostics and truncation warnings stay on stderr.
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

}  // namespace pike::cli
