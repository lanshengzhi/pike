#include "pike/cli/ModelsCommand.hpp"

#include <pike/ai/MagpieGateway.hpp>
#include <pike/support/Result.hpp>

#include <cstdio>

namespace pike::cli {

int RunModelsCommand() {
  pike::EventLoop loop;
  const auto catalog = pike::ai::MagpieGateway::DiscoverCatalog(loop);
  if (!catalog) {
    std::fprintf(stderr, "%s\n", pike::FormatError(catalog.error()).c_str());
    return 2;
  }
  if (catalog->models.empty()) {
    std::fprintf(stderr,
                 "Magpie has no chat models. Add a provider in magpie.\n");
    return 0;
  }
  for (const auto& model : catalog->models) {
    std::printf("%s %s\n", model.id == catalog->default_model ? "*" : " ",
                model.id.c_str());
  }
  return 0;
}

}  // namespace pike::cli
