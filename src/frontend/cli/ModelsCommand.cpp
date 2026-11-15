#include "pike/cli/ModelsCommand.hpp"

#include <pike/ai/Catalog.hpp>
#include <pike/support/Result.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {
namespace {

void WriteStdout(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fputc('\n', stdout);
}

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

}  // namespace

int RunModelsCommand() {
  const auto catalog = pike::ai::LoadCatalog();
  if (!catalog.has_value()) {
    WriteStderr(pike::FormatError(catalog.error()));
    return 2;
  }

  if (catalog->models.empty()) {
    WriteStderr("No models configured. Add entries to "
                "$XDG_CONFIG_HOME/pike/models.json or set PIKE_BASE_URL / "
                "PIKE_ROUTER_URL / ANTHROPIC_API_KEY+ANTHROPIC_MODEL.");
    return 0;
  }

  struct Row {
    std::string model{};
    std::string kind{};
    std::string base_url{};
    std::string key_source{};
  };

  std::vector<Row> rows;
  rows.reserve(catalog->models.size());
  for (const auto& endpoint : catalog->models) {
    rows.push_back(Row{
        .model = (endpoint.id == catalog->default_model ? "* " : "  ") + endpoint.id,
        .kind = endpoint.router ? "router" : "direct",
        .base_url = endpoint.base_url,
        .key_source = endpoint.api_key_env.empty() ? "-" : endpoint.api_key_env,
    });
  }

  const Row header{.model = "MODEL", .kind = "KIND",
                   .base_url = "BASE_URL", .key_source = "API_KEY"};
  std::size_t model_width = header.model.size();
  std::size_t kind_width = header.kind.size();
  std::size_t url_width = header.base_url.size();
  std::size_t key_width = header.key_source.size();
  for (const auto& row : rows) {
    model_width = std::max(model_width, row.model.size());
    kind_width = std::max(kind_width, row.kind.size());
    url_width = std::max(url_width, row.base_url.size());
    key_width = std::max(key_width, row.key_source.size());
  }

  std::string line;
  const auto append = [&line](const std::string& cell, std::size_t width) {
    line += cell;
    line.append(width - cell.size(), ' ');
    line += "  ";
  };
  append(header.model, model_width);
  append(header.kind, kind_width);
  append(header.base_url, url_width);
  line += header.key_source;
  WriteStdout(line);

  for (const auto& row : rows) {
    line.clear();
    append(row.model, model_width);
    append(row.kind, kind_width);
    append(row.base_url, url_width);
    line += row.key_source;
    WriteStdout(line);
  }

  return 0;
}

}  // namespace pike::cli
