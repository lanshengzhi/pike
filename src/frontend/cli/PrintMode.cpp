#include "pike/cli/PrintMode.hpp"

#include "pike/frontend/AppWiring.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

namespace pike::cli {
namespace {

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

}  // namespace

int RunPrintMode(const PrintOptions& options) {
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

  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = std::move(*workspace)}};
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
    if (errno != 0 || end == retries || *end != '\0' ||
        parsed > UINT32_MAX) {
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
          .title = options.prompt,
          .resume_session_id = options.resume_session_id,
          .fork_record_id = options.fork_record_id,
      });
  if (!coordinator.has_value()) {
    WriteStderr(pike::FormatError(coordinator.error()));
    return 2;
  }

  // Print Mode is the first Read Model observer: it submits one
  // SessionCommand and renders assistant text from the same versioned patch
  // stream the interactive TUI consumes.
  bool text_emitted = false;
  [[maybe_unused]] auto stream = (*coordinator)->Subscribe(
      0, [&text_emitted](const pike::session::ReadModelEvent& event) {
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        const auto* delta = std::get_if<pike::session::AssistantTextDelta>(
            &patch->payload);
        if (delta == nullptr) {
          return;
        }
        std::fwrite(delta->text.data(), 1, delta->text.size(), stdout);
        std::fflush(stdout);
        text_emitted = true;
      });

  const auto run = (*coordinator)
                       ->Submit(pike::session::SessionCommand{
                           pike::session::SubmitPrompt{.prompt = options.prompt}});
  if (!run.has_value()) {
    if (text_emitted) {
      std::fputc('\n', stdout);
    }
    WriteStderr(pike::FormatError(run.error()));
    return 1;
  }

  std::fputc('\n', stdout);
  return 0;
}

}  // namespace pike::cli
