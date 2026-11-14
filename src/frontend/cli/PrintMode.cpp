#include "pike/cli/PrintMode.hpp"

#include <pike/ai/Catalog.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ContextCompiler.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <string_view>

namespace pike::cli {
namespace {

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

// Stable correlation id for Session Affinity when the user did not provide
// one: random hex, generated once per process.
std::string GenerateSessionId() {
  std::random_device rng;
  std::string id = "pike-";
  for (int i = 0; i < 4; ++i) {
    const unsigned int word = rng();
    for (int nibble = 0; nibble < 8; ++nibble) {
      id += "0123456789abcdef"[(word >> (nibble * 4)) & 0xf];
    }
  }
  return id;
}

}  // namespace

int RunPrintMode(const PrintOptions& options) {
  const char* provider_env = std::getenv("PIKE_PROVIDER");
  const std::string_view provider =
      provider_env != nullptr ? std::string_view{provider_env} : std::string_view{};

  const pike::session::ContextCompiler compiler;
  const std::vector<pike::session::ConversationRecord> records{
      pike::session::UserPromptRecord{.text = options.prompt},
  };
  pike::ai::InferenceRequest request =
      compiler.Compile("You are pike, a deterministic coding-agent runtime.", records);

  // Outlives the adapter: the adapter's transport registers on the reactor.
  pike::EventLoop loop;
  std::unique_ptr<pike::ai::ProviderAdapter> adapter;
  if (provider == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script.has_value()) {
      WriteStderr(pike::FormatError(script.error()));
      return 2;
    }
    adapter = std::make_unique<pike::ai::MockAdapter>(std::move(*script));
  } else if (provider == "openai") {
    auto catalog = pike::ai::LoadCatalog();
    if (!catalog.has_value()) {
      WriteStderr(pike::FormatError(catalog.error()));
      return 2;
    }
    const pike::ai::ModelEndpoint* endpoint =
        pike::ai::ResolveEndpoint(*catalog, request.model);
    if (endpoint == nullptr) {
      WriteStderr("Error: PIKE_PROVIDER=openai but no model endpoint is configured "
                  "for the requested model (set PIKE_BASE_URL or add entries to "
                  "$XDG_CONFIG_HOME/pike/models.json)");
      return 2;
    }
    request.model = endpoint->id;

    std::string session_affinity;
    if (endpoint->router) {
      if (const char* env_id = std::getenv("PIKE_SESSION_ID");
          env_id != nullptr && env_id[0] != '\0') {
        session_affinity = env_id;
      } else {
        session_affinity = GenerateSessionId();
      }
    }

    auto created = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = endpoint->base_url,
               .api_key = endpoint->api_key,
               .router = endpoint->router,
               .session_affinity = std::move(session_affinity)});
    if (!created.has_value()) {
      WriteStderr(pike::FormatError(created.error()));
      return 2;
    }
    adapter = std::make_unique<pike::ai::OpenAiCompatAdapter>(std::move(*created));
  } else if (provider.empty()) {
    WriteStderr("Error: --print requires PIKE_PROVIDER to select an adapter "
                "(this build supports: mock, openai)");
    return 2;
  } else {
    WriteStderr(std::string{"Error: unsupported PIKE_PROVIDER '"} + std::string{provider} +
                "' (this build supports: mock, openai)");
    return 2;
  }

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
