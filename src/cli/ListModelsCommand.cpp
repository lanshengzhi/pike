#include "pike/cli/ListModelsCommand.hpp"

#include "CliModelRuntime.hpp"
#include "CliUtils.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::cli {
namespace {

void RefreshOnlineCatalog(detail::CliModelRuntime& cli_rt,
                          std::string_view provider_filter, bool force_refresh,
                          std::vector<std::string>& warnings) {
  auto& runtime = cli_rt.Runtime();
  auto refreshed = detail::RunTaskSync(
      cli_rt.loop,
      runtime.Catalog().Refresh(pike::ai::CatalogRefreshOptions{
          .provider = std::string{provider_filter},
          .force_refresh = force_refresh,
          .save_cache = true,
      }),
      std::chrono::seconds{15});
  if (!refreshed.has_value()) {
    warnings.push_back(
        refreshed.error().code == pike::ErrorCode::kTimeout
            ? "Timed out refreshing remote /models catalog; falling back to "
              "cached/declared models"
            : "Failed refreshing remote /models catalog: " +
                  refreshed.error().message +
                  "; falling back to cached/declared models");
    return;
  }

  const std::vector<pike::ai::ModelInfo> current_models =
      runtime.Catalog().AvailableModels();
  for (const pike::ai::ProviderRefreshResult& pr : refreshed->providers) {
    if (pr.outcome != pike::ai::ProviderRefreshOutcome::kFailed) {
      continue;
    }
    const bool has_fallback =
        std::ranges::any_of(current_models, [&](const pike::ai::ModelInfo& m) {
          return m.provider == pr.provider;
        });
    warnings.push_back(
        "Failed refreshing models from '" + pr.provider +
        "': " + pr.error_message +
        (has_fallback ? " (using cached/declared catalog)" : ""));
  }
  if (!refreshed->cache_save_error.empty()) {
    warnings.push_back("Could not save model catalog cache: " +
                       refreshed->cache_save_error);
  }
}

std::vector<pike::ai::ModelInfo> FilterChatModelsForProvider(
    std::vector<pike::ai::ModelInfo> raw, std::string_view provider_filter) {
  std::vector<pike::ai::ModelInfo> out;
  for (pike::ai::ModelInfo& m : raw) {
    if (m.kind == pike::ai::ModelKind::kChat &&
        (provider_filter.empty() || m.provider == provider_filter)) {
      out.push_back(std::move(m));
    }
  }
  return out;
}

}  // namespace

int RunListModels(const ListModelsOptions& options) {
  pike::ai::OpenOptions open_opts{
      .offline = options.offline,
      .allow_env_mock = true,
  };
  if (const char* env_ws = std::getenv("PIKE_WORKSPACE");
      env_ws != nullptr && env_ws[0] != '\0') {
    open_opts.cwd = env_ws;
  }

  auto cli_rt = detail::CliModelRuntime::Open(std::move(open_opts));
  if (!cli_rt.has_value()) {
    detail::EmitErr(pike::FormatError(cli_rt.error()));
    return 2;
  }

  auto& runtime = (*cli_rt)->Runtime();
  std::string provider_filter;
  if (!runtime.Inference().IsMock()) {
    if (const char* penv = std::getenv("PIKE_PROVIDER");
        penv != nullptr && *penv != '\0' && std::string_view{penv} != "mock") {
      provider_filter = penv;
    }
  }

  std::vector<std::string> warnings = runtime.Catalog().Diagnostics();
  if (!runtime.Inference().IsMock() && !runtime.Catalog().IsOffline()) {
    RefreshOnlineCatalog(**cli_rt, provider_filter, options.refresh, warnings);
  }
  for (const std::string& warning : warnings) {
    detail::EmitErr("Warning: " + warning);
  }

  const bool mock_fallback = runtime.Inference().IsMock() &&
                             runtime.Catalog().AvailableModels().empty();
  std::vector<pike::ai::ModelInfo> models = FilterChatModelsForProvider(
      runtime.Catalog().AvailableModels(), provider_filter);
  if (mock_fallback) {
    models.push_back(pike::ai::ModelInfo{
        .id = "mock",
        .name = "Mock Model",
        .provider = "mock",
        .kind = pike::ai::ModelKind::kChat,
        .input_modalities = {pike::ai::InputModality::kText,
                             pike::ai::InputModality::kImage},
        .reasoning_levels =
            pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
        .context_window = 200000,
        .max_output_tokens = 16384,
    });
  }

  std::vector<pike::ai::ProviderStatus> provider_statuses;
  for (pike::ai::ProviderStatus& st : runtime.Catalog().ProviderStatuses()) {
    if (provider_filter.empty() || st.name == provider_filter) {
      provider_statuses.push_back(std::move(st));
    }
  }

  const bool dim_ansi = ::isatty(STDOUT_FILENO) != 0;
  auto finish = [&]() {
    if (options.all) {
      detail::EmitInactiveProviders(provider_statuses, false, dim_ansi);
    }
    std::fflush(stdout);
    return 0;
  };

  const bool any_ready =
      runtime.Inference().IsMock() ||
      std::ranges::any_of(provider_statuses, &pike::ai::ProviderStatus::ready);
  if (!any_ready && models.empty()) {
    detail::EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
    return finish();
  }
  if (models.empty()) {
    detail::EmitOut(
        "No cached or declared models available. Run 'pike --list-models "
        "--refresh' online or declare models in config.json.");
    return finish();
  }

  if (options.search_pattern.has_value() && !options.search_pattern->empty()) {
    models = mock_fallback
                 ? pike::ai::FuzzyFilterModels(models, *options.search_pattern)
                 : FilterChatModelsForProvider(
                       runtime.Catalog().FilterModels(*options.search_pattern),
                       provider_filter);
    if (models.empty()) {
      detail::EmitOut("No models matching \"" +
                      std::string{*options.search_pattern} + "\"");
      return finish();
    }
  }

  std::ranges::sort(
      models, [](const pike::ai::ModelInfo& a, const pike::ai::ModelInfo& b) {
        return a.provider != b.provider ? a.provider < b.provider : a.id < b.id;
      });

  std::vector<std::vector<std::string>> rows;
  rows.reserve(models.size() + 1);
  rows.push_back({"provider", "model", "context", "max-out", "thinking",
                  "images", "source"});
  for (const pike::ai::ModelInfo& m : models) {
    rows.push_back({
        m.provider.empty() ? std::string{"custom"} : m.provider,
        m.id,
        pike::ai::FormatTokenCount(m.context_window),
        pike::ai::FormatTokenCount(m.max_output_tokens),
        m.SupportsReasoning() ? "yes" : "no",
        m.SupportsImageInput() ? "yes" : "no",
        std::string{pike::ai::MetadataProvenanceName(m.provenance)},
    });
  }
  for (const std::string& line : detail::FormatTableLines(rows, {}, true)) {
    detail::EmitOut(line);
  }
  return finish();
}

}  // namespace pike::cli
