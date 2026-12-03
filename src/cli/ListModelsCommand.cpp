#include "pike/cli/ListModelsCommand.hpp"

#include "CliModelRuntime.hpp"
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

struct ModelRow {
  std::string provider;
  std::string model;
  std::string context;
  std::string max_out;
  std::string thinking;
  std::string images;
  std::string source;
};

void EmitOut(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
}

void EmitErr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
}

// Computes terminal column width for ASCII + UTF-8 em-dash (`—` = 1 cell).
std::size_t DisplayWidth(std::string_view text) noexcept {
  std::size_t width = 0;
  for (const char ch : text) {
    const auto b = static_cast<unsigned char>(ch);
    if ((b & 0xC0U) != 0x80U) {
      ++width;
    }
  }
  return width;
}

std::string PadRight(std::string_view text, std::size_t width) {
  std::string out{text};
  const std::size_t w = DisplayWidth(text);
  if (w < width) {
    out.append(width - w, ' ');
  }
  return out;
}

std::string_view ProtocolDisplayName(
    const pike::ai::ProviderStatus& st) noexcept {
  if (st.protocol.has_value()) {
    return pike::ai::ProviderProtocolName(*st.protocol);
  }
  return !st.protocol_name.empty() ? std::string_view{st.protocol_name}
                                   : std::string_view{"<invalid>"};
}

void PrintInactiveProviders(
    const std::vector<pike::ai::ProviderStatus>& statuses, bool dim_ansi) {
  std::vector<const pike::ai::ProviderStatus*> inactive;
  bool any_invalid_protocol = false;
  for (const pike::ai::ProviderStatus& st : statuses) {
    if (!st.ready) {
      inactive.push_back(&st);
      if (!st.protocol.has_value()) {
        any_invalid_protocol = true;
      }
    }
  }
  if (inactive.empty()) {
    return;
  }
  EmitOut(any_invalid_protocol
              ? "\nInactive providers (missing credentials or invalid "
                "configuration):\n"
              : "\nInactive providers (missing credentials):\n");
  std::size_t w_name = 0;
  std::size_t w_kind = 0;
  std::size_t w_proto = 0;
  for (const auto* st : inactive) {
    w_name = std::max(w_name, st->name.size());
    const std::string_view kind = st->is_preset ? "preset" : "configured";
    w_kind = std::max(w_kind, kind.size());
    w_proto = std::max(w_proto, ProtocolDisplayName(*st).size());
  }
  for (const auto* st : inactive) {
    const std::string_view kind = st->is_preset ? "preset" : "configured";
    std::string line = "  " + PadRight(st->name, w_name) + "  " +
                       PadRight(kind, w_kind) + "  " +
                       PadRight(ProtocolDisplayName(*st), w_proto);
    if (!st->missing_reason.empty()) {
      line += "  ";
      line += st->missing_reason;
    }
    if (dim_ansi) {
      EmitOut("\x1b[2m" + line + "\x1b[0m\n");
    } else {
      EmitOut(line + "\n");
    }
  }
}

bool HasModelsForProvider(const std::vector<pike::ai::ModelInfo>& models,
                          std::string_view provider) noexcept {
  return std::ranges::any_of(models, [&](const pike::ai::ModelInfo& m) {
    return m.provider == provider;
  });
}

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
    if (refreshed.error().code == pike::ErrorCode::kTimeout) {
      warnings.emplace_back(
          "Timed out refreshing remote /models catalog; falling back to "
          "cached/declared models");
    } else {
      warnings.push_back("Failed refreshing remote /models catalog: " +
                         refreshed.error().message +
                         "; falling back to cached/declared models");
    }
    return;
  }

  const std::vector<pike::ai::ModelInfo> current_models =
      runtime.Catalog().AvailableModels();
  for (const pike::ai::ProviderRefreshResult& pr : refreshed->providers) {
    if (pr.outcome != pike::ai::ProviderRefreshOutcome::kFailed) {
      continue;
    }
    std::string msg = "Failed refreshing models from '" + pr.provider +
                      "': " + pr.error_message;
    if (HasModelsForProvider(current_models, pr.provider)) {
      msg += " (using cached/declared catalog)";
    }
    warnings.push_back(std::move(msg));
  }
  if (!refreshed->cache_save_error.empty()) {
    warnings.push_back("Could not save model catalog cache: " +
                       refreshed->cache_save_error);
  }
}

pike::ai::ModelInfo MakeFallbackMockModel() {
  return pike::ai::ModelInfo{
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
  };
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
    EmitErr(pike::FormatError(cli_rt.error()) + "\n");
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
    EmitErr("Warning: " + warning + "\n");
  }

  const bool mock_fallback = runtime.Inference().IsMock() &&
                             runtime.Catalog().AvailableModels().empty();
  std::vector<pike::ai::ModelInfo> models = FilterChatModelsForProvider(
      runtime.Catalog().AvailableModels(), provider_filter);
  if (mock_fallback) {
    models.push_back(MakeFallbackMockModel());
  }

  std::vector<pike::ai::ProviderStatus> provider_statuses;
  for (pike::ai::ProviderStatus& st : runtime.Catalog().ProviderStatuses()) {
    if (provider_filter.empty() || st.name == provider_filter) {
      provider_statuses.push_back(std::move(st));
    }
  }

  const bool dim_ansi = ::isatty(STDOUT_FILENO) != 0;
  bool any_ready_provider = runtime.Inference().IsMock();
  for (const pike::ai::ProviderStatus& st : provider_statuses) {
    if (st.ready) {
      any_ready_provider = true;
      break;
    }
  }

  if (!any_ready_provider && models.empty()) {
    EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.\n");
    if (options.all) {
      PrintInactiveProviders(provider_statuses, dim_ansi);
    }
    std::fflush(stdout);
    return 0;
  }

  if (models.empty()) {
    EmitOut(
        "No cached or declared models available. Run 'pike --list-models "
        "--refresh' online or declare models in config.json.\n");
    if (options.all) {
      PrintInactiveProviders(provider_statuses, dim_ansi);
    }
    std::fflush(stdout);
    return 0;
  }

  if (options.search_pattern.has_value() && !options.search_pattern->empty()) {
    models = mock_fallback
                 ? pike::ai::FuzzyFilterModels(models, *options.search_pattern)
                 : FilterChatModelsForProvider(
                       runtime.Catalog().FilterModels(*options.search_pattern),
                       provider_filter);
    if (models.empty()) {
      EmitOut("No models matching \"" + std::string{*options.search_pattern} +
              "\"\n");
      if (options.all) {
        PrintInactiveProviders(provider_statuses, dim_ansi);
      }
      std::fflush(stdout);
      return 0;
    }
  }

  std::sort(models.begin(), models.end(),
            [](const pike::ai::ModelInfo& a, const pike::ai::ModelInfo& b) {
              if (a.provider != b.provider) {
                return a.provider < b.provider;
              }
              return a.id < b.id;
            });

  std::vector<ModelRow> rows;
  rows.reserve(models.size());
  for (const pike::ai::ModelInfo& m : models) {
    rows.push_back(ModelRow{
        .provider = m.provider.empty() ? std::string{"custom"} : m.provider,
        .model = m.id,
        .context = pike::ai::FormatTokenCount(m.context_window),
        .max_out = pike::ai::FormatTokenCount(m.max_output_tokens),
        .thinking = m.SupportsReasoning() ? "yes" : "no",
        .images = m.SupportsImageInput() ? "yes" : "no",
        .source = std::string{pike::ai::MetadataProvenanceName(m.provenance)},
    });
  }

  const ModelRow header{
      .provider = "provider",
      .model = "model",
      .context = "context",
      .max_out = "max-out",
      .thinking = "thinking",
      .images = "images",
      .source = "source",
  };
  std::size_t w_provider = DisplayWidth(header.provider);
  std::size_t w_model = DisplayWidth(header.model);
  std::size_t w_context = DisplayWidth(header.context);
  std::size_t w_max_out = DisplayWidth(header.max_out);
  std::size_t w_thinking = DisplayWidth(header.thinking);
  std::size_t w_images = DisplayWidth(header.images);
  std::size_t w_source = DisplayWidth(header.source);
  for (const ModelRow& r : rows) {
    w_provider = std::max(w_provider, DisplayWidth(r.provider));
    w_model = std::max(w_model, DisplayWidth(r.model));
    w_context = std::max(w_context, DisplayWidth(r.context));
    w_max_out = std::max(w_max_out, DisplayWidth(r.max_out));
    w_thinking = std::max(w_thinking, DisplayWidth(r.thinking));
    w_images = std::max(w_images, DisplayWidth(r.images));
    w_source = std::max(w_source, DisplayWidth(r.source));
  }

  auto print_row = [&](const ModelRow& r) {
    const std::string line =
        PadRight(r.provider, w_provider) + "  " + PadRight(r.model, w_model) +
        "  " + PadRight(r.context, w_context) + "  " +
        PadRight(r.max_out, w_max_out) + "  " +
        PadRight(r.thinking, w_thinking) + "  " + PadRight(r.images, w_images) +
        "  " + PadRight(r.source, w_source) + "\n";
    EmitOut(line);
  };

  print_row(header);
  for (const ModelRow& r : rows) {
    print_row(r);
  }
  if (options.all) {
    PrintInactiveProviders(provider_statuses, dim_ansi);
  }
  std::fflush(stdout);
  return 0;
}

}  // namespace pike::cli
