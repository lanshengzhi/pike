#include "pike/cli/PrintMode.hpp"

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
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
  if (options.prompt.empty()) {
    WriteStderr("Error: --print requires a prompt (usage: pike --print \"PROMPT\")");
    return 2;
  }

  const char* provider_env = std::getenv("PIKE_PROVIDER");
  const std::string_view provider =
      provider_env != nullptr ? std::string_view{provider_env} : std::string_view{};

  std::unique_ptr<pike::ai::ProviderAdapter> adapter;
  if (provider == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script.has_value()) {
      WriteStderr(pike::FormatError(script.error()));
      return 2;
    }
    adapter = std::make_unique<pike::ai::MockAdapter>(std::move(*script));
  } else if (provider.empty()) {
    WriteStderr("Error: --print requires PIKE_PROVIDER to select an adapter "
                "(this build supports: mock)");
    return 2;
  } else {
    WriteStderr(std::string{"Error: unsupported PIKE_PROVIDER '"} + std::string{provider} +
                "' (this build supports: mock)");
    return 2;
  }

  const pike::session::ContextCompiler compiler;
  const std::vector<pike::session::ConversationRecord> records{
      pike::session::UserPromptRecord{.text = options.prompt},
  };
  const pike::ai::InferenceRequest request =
      compiler.Compile("You are pike, a deterministic coding-agent runtime.", records);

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
