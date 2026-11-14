#include "pike/cli/PrintMode.hpp"

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstdio>
#include <cstdlib>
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
  } else if (provider.empty()) {
    WriteStderr("Error: --print requires PIKE_PROVIDER to select an adapter "
                "(this build supports: mock, anthropic)");
    return 2;
  } else {
    WriteStderr(std::string{"Error: unsupported PIKE_PROVIDER '"} + std::string{provider} +
                "' (this build supports: mock, anthropic)");
    return 2;
  }

  const pike::session::ContextCompiler compiler;
  const std::vector<pike::session::ConversationRecord> records{
      pike::session::UserPromptRecord{.text = options.prompt},
  };
  const pike::ai::InferenceRequest request =
      compiler.Compile("You are pike, a deterministic coding-agent runtime.",
                       records, model);

  bool text_emitted = false;
  const auto stream_result =
      adapter->Stream(request, [&text_emitted](const pike::ai::StreamEvent& event) {
        if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
          std::fwrite(delta->text.data(), 1, delta->text.size(), stdout);
          std::fflush(stdout);
          text_emitted = true;
        }
      });
  if (!stream_result.has_value()) {
    if (text_emitted) {
      std::fputc('\n', stdout);
    }
    WriteStderr(pike::FormatError(stream_result.error()));
    return 1;
  }

  std::fputc('\n', stdout);
  return 0;
}

}  // namespace pike::cli
