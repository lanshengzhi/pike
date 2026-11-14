#include "pike/cli/PrintMode.hpp"

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include <pike/ai/Catalog.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>
#include <pike/tools/McpConfig.hpp>
#include <pike/tools/McpHttpClient.hpp>
#include <pike/tools/McpStdioClient.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <limits.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pike::cli {
namespace {

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

// Built-in tools execute inside the workspace: PIKE_WORKSPACE when set,
// otherwise the current working directory.
pike::Result<std::string> ResolveWorkspaceRoot() {
  if (const char* env = std::getenv("PIKE_WORKSPACE");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  char cwd[PATH_MAX];
  if (::getcwd(cwd, sizeof(cwd)) == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot resolve the working directory: "} +
                          std::strerror(errno));
  }
  return std::string{cwd};
}

}  // namespace

int RunPrintMode(const PrintOptions& options) {
  const char* provider_env = std::getenv("PIKE_PROVIDER");
  const std::string_view provider =
      provider_env != nullptr ? std::string_view{provider_env} : std::string_view{};

  // Live providers drive the reactor in-process; the loop and transport must
  // outlive the stream call below.
  pike::EventLoop loop;
  std::optional<pike::ai::HttpTransport> transport;
  std::unique_ptr<pike::ai::ProviderAdapter> adapter;
  std::string model{};

  if (provider == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script.has_value()) {
      WriteStderr(pike::FormatError(script.error()));
      return 2;
    }
    adapter = std::make_unique<pike::ai::MockAdapter>(std::move(*script));
  } else if (provider == "anthropic") {
    const char* key = std::getenv("PIKE_API_KEY");
    if (key == nullptr || *key == '\0') {
      key = std::getenv("ANTHROPIC_API_KEY");
    }
    if (key == nullptr || *key == '\0') {
      WriteStderr("Error: PIKE_PROVIDER=anthropic requires PIKE_API_KEY or "
                  "ANTHROPIC_API_KEY");
      return 2;
    }
    const char* model_env = std::getenv("PIKE_MODEL");
    if (model_env == nullptr || *model_env == '\0') {
      model_env = std::getenv("ANTHROPIC_MODEL");
    }
    if (model_env == nullptr || *model_env == '\0') {
      WriteStderr("Error: PIKE_PROVIDER=anthropic requires PIKE_MODEL or "
                  "ANTHROPIC_MODEL");
      return 2;
    }
    model = model_env;

    pike::ai::AnthropicAdapter::Config config;
    config.api_key = key;
    if (const char* base = std::getenv("PIKE_BASE_URL");
        base != nullptr && *base != '\0') {
      config.base_url = base;
    } else if (const char* base = std::getenv("ANTHROPIC_BASE_URL");
               base != nullptr && *base != '\0') {
      config.base_url = base;
    }

    auto transport_result = pike::ai::HttpTransport::Create(loop);
    if (!transport_result.has_value()) {
      WriteStderr(pike::FormatError(transport_result.error()));
      return 2;
    }
    transport.emplace(std::move(*transport_result));
    adapter = std::make_unique<pike::ai::AnthropicAdapter>(loop, *transport,
                                                           std::move(config));
  } else if (provider == "openai") {
    auto catalog = pike::ai::LoadCatalog();
    if (!catalog.has_value()) {
      WriteStderr(pike::FormatError(catalog.error()));
      return 2;
    }
    const pike::ai::ModelEndpoint* endpoint = pike::ai::ResolveEndpoint(*catalog, {});
    if (endpoint == nullptr) {
      WriteStderr("Error: PIKE_PROVIDER=openai but no model endpoint is configured "
                  "for the requested model (set PIKE_BASE_URL or add entries to "
                  "$XDG_CONFIG_HOME/pike/models.json)");
      return 2;
    }
    model = endpoint->id;

    // Session Affinity is set from the durable session identity once the
    // session is opened/resumed below, so a fresh process, a resume, and a
    // fork all correlate turns by the actual active session (not a
    // per-process id).
    auto created = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = endpoint->base_url,
               .api_key = endpoint->api_key,
               .router = endpoint->router});
    if (!created.has_value()) {
      WriteStderr(pike::FormatError(created.error()));
      return 2;
    }
    adapter = std::make_unique<pike::ai::OpenAiCompatAdapter>(std::move(*created));
  } else if (provider.empty()) {
    WriteStderr("Error: --print requires PIKE_PROVIDER to select an adapter "
                "(this build supports: mock, openai, anthropic)");
    return 2;
  } else {
    WriteStderr(std::string{"Error: unsupported PIKE_PROVIDER '"} + std::string{provider} +
                "' (this build supports: mock, openai, anthropic)");
    return 2;
  }

  auto workspace = ResolveWorkspaceRoot();
  if (!workspace.has_value()) {
    WriteStderr(pike::FormatError(workspace.error()));
    return 2;
  }

  // Configured MCP stdio servers launch before the turn starts. Their client
  // outlives the pipeline so Tool Pipeline handlers never dangle.
  auto mcp_config = pike::tools::LoadMcpConfig();
  if (!mcp_config.has_value()) {
    WriteStderr(pike::FormatError(mcp_config.error()));
    return 2;
  }
  std::vector<std::unique_ptr<pike::tools::McpStdioClient>> mcp_stdio_clients;
  std::vector<std::unique_ptr<pike::tools::McpHttpClient>> mcp_http_clients;
  for (const pike::tools::McpServerDefinition& server : mcp_config->servers) {
    if (server.transport == pike::tools::McpTransport::kStdio) {
      auto client = std::make_unique<pike::tools::McpStdioClient>(loop);
      auto started = client->Start(server.stdio);
      if (!started.has_value()) {
        WriteStderr(pike::FormatError(started.error().ToError()));
        return 2;
      }
      mcp_stdio_clients.push_back(std::move(client));
      continue;
    }

    // Streamable-HTTP servers share one transport so PIKE_TRACE numbers their
    // transfers deterministically; the anthropic branch may already own it.
    if (!transport.has_value()) {
      auto created = pike::ai::HttpTransport::Create(loop);
      if (!created.has_value()) {
        WriteStderr(pike::FormatError(created.error()));
        return 2;
      }
      transport.emplace(std::move(*created));
    }
    const std::string server_name = server.http.name;
    auto client = std::make_unique<pike::tools::McpHttpClient>(
        loop, *transport,
        [server_name](std::string_view url) {
          WriteStderr("MCP server '" + server_name +
                      "' requires OAuth authorization; open:\n" +
                      std::string{url});
        });
    auto started = client->Start(server.http);
    if (!started.has_value()) {
      WriteStderr(pike::FormatError(started.error().ToError()));
      return 2;
    }
    mcp_http_clients.push_back(std::move(client));
  }

  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = std::move(*workspace)}};
  for (const std::unique_ptr<pike::tools::McpStdioClient>& client :
       mcp_stdio_clients) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      WriteStderr(pike::FormatError(registered.error()));
      return 2;
    }
  }
  for (const std::unique_ptr<pike::tools::McpHttpClient>& client :
       mcp_http_clients) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      WriteStderr(pike::FormatError(registered.error()));
      return 2;
    }
  }

  std::string system_prompt =
      "You are pike, a deterministic coding-agent runtime. You can use the "
      "built-in workspace tools read_file, write_file, edit_file, bash, and "
      "codemode (JavaScript that calls those tools asynchronously).";
  if (!mcp_stdio_clients.empty() || !mcp_http_clients.empty()) {
    system_prompt +=
        " MCP server tools are available under the mcp__<server>__<tool> names.";
  }

  // Every run owns a durable session. A fresh process resumes the persisted
  // branched tree and active cursor; --fork re-points that cursor before the
  // next prompt branches from an earlier record.
  auto db_path = pike::session::DefaultSessionDatabasePath();
  if (!db_path.has_value()) {
    WriteStderr(pike::FormatError(db_path.error()));
    return 2;
  }
  auto journal = pike::session::JournalWriter::Open(*db_path);
  if (!journal.has_value()) {
    WriteStderr(pike::FormatError(journal.error()));
    return 2;
  }

  std::unique_ptr<pike::session::ConversationHistory> history;
  if (!options.resume_session_id.empty()) {
    auto loaded = pike::session::ConversationHistory::Load(
        *journal, options.resume_session_id);
    if (!loaded.has_value()) {
      WriteStderr(pike::FormatError(loaded.error()));
      return 2;
    }
    history =
        std::make_unique<pike::session::ConversationHistory>(std::move(*loaded));
  } else {
    auto created =
        pike::session::ConversationHistory::Create(*journal, options.prompt);
    if (!created.has_value()) {
      WriteStderr(pike::FormatError(created.error()));
      return 2;
    }
    history = std::make_unique<pike::session::ConversationHistory>(
        std::move(*created));
  }

  // Print Mode is the first Read Model observer: it submits one
  // SessionCommand and renders assistant text from the same versioned patch
  // stream the interactive TUI consumes.
  pike::session::SessionCoordinator::Config coordinator_config;
  coordinator_config.system_prompt = std::move(system_prompt);
  coordinator_config.model = std::move(model);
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
  pike::session::SessionCoordinator coordinator{loop, *adapter, pipeline,
                                                *history,
                                                std::move(coordinator_config)};

  if (!options.fork_record_id.empty()) {
    const auto forked = coordinator.Submit(
        pike::session::SessionCommand{pike::session::SwitchBranch{
            .record_id = options.fork_record_id}});
    if (!forked.has_value()) {
      WriteStderr(pike::FormatError(forked.error()));
      return 2;
    }
  }

  bool text_emitted = false;
  [[maybe_unused]] auto stream = coordinator.Subscribe(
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

  const auto run = coordinator.Submit(pike::session::SessionCommand{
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
