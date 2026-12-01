#include "pike/cli/ListModelsCommand.hpp"

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/frontend/ProviderManager.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <unistd.h>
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

void EmitOut(std::string* out, std::string_view text) {
  if (out != nullptr) {
    out->append(text);
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stdout);
}

void EmitErr(std::string* err, std::string_view text) {
  if (err != nullptr) {
    err->append(text);
    return;
  }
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

void PrintInactiveProviders(
    const std::vector<pike::ai::ProviderStatus>& statuses, bool dim_ansi,
    std::string* out) {
  std::vector<const pike::ai::ProviderStatus*> inactive;
  for (const pike::ai::ProviderStatus& st : statuses) {
    if (!st.ready) {
      inactive.push_back(&st);
    }
  }
  if (inactive.empty()) {
    return;
  }
  EmitOut(out, "\nInactive providers (missing credentials):\n");
  std::size_t w_name = 0;
  std::size_t w_kind = 0;
  for (const auto* st : inactive) {
    w_name = std::max(w_name, st->name.size());
    const std::string_view kind = st->is_preset ? "preset" : "configured";
    w_kind = std::max(w_kind, kind.size());
  }
  for (const auto* st : inactive) {
    const std::string_view kind = st->is_preset ? "preset" : "configured";
    std::string line =
        "  " + PadRight(st->name, w_name) + "  " + PadRight(kind, w_kind) +
        "  " + std::string{pike::ai::ProviderProtocolName(st->protocol)};
    if (!st->missing_reason.empty()) {
      line += "  ";
      line += st->missing_reason;
    }
    if (dim_ansi) {
      EmitOut(out, "\x1b[2m" + line + "\x1b[0m\n");
    } else {
      EmitOut(out, line + "\n");
    }
  }
}

}  // namespace

int RunListModels(const ListModelsOptions& options, std::string* out,
                  std::string* err, pike::EventLoop* external_loop) {
  const pike::frontend::ProviderManager manager{};
  auto discovered = manager.DiscoverCatalog(
      pike::frontend::ModelDiscoveryOptions{
          .offline = options.offline,
          .force_refresh = options.refresh,
      },
      external_loop);
  if (!discovered.has_value()) {
    EmitErr(err, pike::FormatError(discovered.error()) + "\n");
    return 2;
  }

  for (const std::string& warning : discovered->warnings) {
    EmitErr(err, "Warning: " + warning + "\n");
  }

  const bool dim_ansi = (out == nullptr && ::isatty(STDOUT_FILENO) != 0);
  bool any_ready_provider = discovered->using_mock_adapter;
  for (const pike::ai::ProviderStatus& st : discovered->provider_statuses) {
    if (st.ready) {
      any_ready_provider = true;
      break;
    }
  }

  std::vector<pike::ai::ModelInfo> models = std::move(discovered->models);
  if (!any_ready_provider && models.empty()) {
    EmitOut(out,
            "No ready providers configured. Run 'pike provider add' or "
            "'pike provider login <provider>' to configure a provider.\n");
    if (options.all) {
      PrintInactiveProviders(discovered->provider_statuses, dim_ansi, out);
    }
    if (out == nullptr) {
      std::fflush(stdout);
    }
    return 0;
  }

  if (models.empty()) {
    EmitOut(out,
            "No cached or declared models available. Run 'pike --list-models "
            "--refresh' online or declare models in config.json.\n");
    if (options.all) {
      PrintInactiveProviders(discovered->provider_statuses, dim_ansi, out);
    }
    if (out == nullptr) {
      std::fflush(stdout);
    }
    return 0;
  }

  if (options.search_pattern.has_value() && !options.search_pattern->empty()) {
    models = pike::ai::FuzzyFilterModels(models, *options.search_pattern);
    if (models.empty()) {
      EmitOut(out, "No models matching \"" +
                       std::string{*options.search_pattern} + "\"\n");
      if (options.all) {
        PrintInactiveProviders(discovered->provider_statuses, dim_ansi, out);
      }
      if (out == nullptr) {
        std::fflush(stdout);
      }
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
    EmitOut(out, line);
  };

  print_row(header);
  for (const ModelRow& r : rows) {
    print_row(r);
  }
  if (options.all) {
    PrintInactiveProviders(discovered->provider_statuses, dim_ansi, out);
  }
  if (out == nullptr) {
    std::fflush(stdout);
  }
  return 0;
}

}  // namespace pike::cli
