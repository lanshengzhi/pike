#include "pike/cli/ListModelsCommand.hpp"

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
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
};

std::string PadRight(std::string_view text, std::size_t width) {
  std::string out{text};
  if (out.size() < width) {
    out.append(width - out.size(), ' ');
  }
  return out;
}

}  // namespace

int RunListModels(std::optional<std::string_view> search_pattern,
                  bool offline) {
  auto discovered = pike::frontend::FrontendRuntime::DiscoverModels(offline);
  if (!discovered.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(discovered.error()).c_str());
    return 2;
  }

  std::vector<pike::ai::ModelInfo> models = std::move(*discovered);
  if (models.empty()) {
    std::fputs(
        "No models available. Check your local model gateway configuration.\n",
        stdout);
    return 0;
  }

  if (search_pattern.has_value() && !search_pattern->empty()) {
    models = pike::ai::FuzzyFilterModels(models, *search_pattern);
    if (models.empty()) {
      std::fprintf(stdout, "No models matching \"%.*s\"\n",
                   static_cast<int>(search_pattern->size()),
                   search_pattern->data());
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
        .provider = m.provider.empty() ? std::string{"gateway"} : m.provider,
        .model = m.id,
        .context = pike::ai::FormatTokenCount(m.context_window),
        .max_out = pike::ai::FormatTokenCount(m.max_output_tokens),
        .thinking = m.SupportsReasoning() ? "yes" : "no",
        .images = m.SupportsImageInput() ? "yes" : "no",
    });
  }

  const ModelRow header{
      .provider = "provider",
      .model = "model",
      .context = "context",
      .max_out = "max-out",
      .thinking = "thinking",
      .images = "images",
  };
  std::size_t w_provider = header.provider.size();
  std::size_t w_model = header.model.size();
  std::size_t w_context = header.context.size();
  std::size_t w_max_out = header.max_out.size();
  std::size_t w_thinking = header.thinking.size();
  std::size_t w_images = header.images.size();
  for (const ModelRow& r : rows) {
    w_provider = std::max(w_provider, r.provider.size());
    w_model = std::max(w_model, r.model.size());
    w_context = std::max(w_context, r.context.size());
    w_max_out = std::max(w_max_out, r.max_out.size());
    w_thinking = std::max(w_thinking, r.thinking.size());
    w_images = std::max(w_images, r.images.size());
  }

  auto print_row = [&](const ModelRow& r) {
    const std::string line =
        PadRight(r.provider, w_provider) + "  " + PadRight(r.model, w_model) +
        "  " + PadRight(r.context, w_context) + "  " +
        PadRight(r.max_out, w_max_out) + "  " +
        PadRight(r.thinking, w_thinking) + "  " + PadRight(r.images, w_images);
    std::fprintf(stdout, "%s\n", line.c_str());
  };

  print_row(header);
  for (const ModelRow& r : rows) {
    print_row(r);
  }
  std::fflush(stdout);
  return 0;
}

}  // namespace pike::cli
