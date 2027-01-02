#include "pike/cli/HostProtocol.hpp"

namespace pike::cli {

void WriteHostTokenUsageJson(pike::json::Writer& writer,
                             const pike::ai::TokenUsage& usage) {
  writer.BeginObject();
  writer.Field("input", usage.input);
  writer.Field("output", usage.output);
  writer.Field("cache_read", usage.cache_read);
  writer.Field("cache_write", usage.cache_write);
  writer.OptField("cache_write_1h", usage.cache_write_1h);
  writer.OptField("reasoning", usage.reasoning);
  writer.Field("total_tokens", usage.total_tokens);
  if (usage.cost.has_value()) {
    writer.BeginObject("cost");
    writer.Field("input", usage.cost->input);
    writer.Field("output", usage.cost->output);
    writer.Field("cache_read", usage.cost->cache_read);
    writer.Field("cache_write", usage.cost->cache_write);
    writer.Field("total", usage.cost->total);
    writer.Field("source", pike::ai::CostSourceName(usage.cost->Source()));
    writer.OptField("list_total", usage.cost->list_total);
    writer.EndObject();
  }
  writer.EndObject();
}

}  // namespace pike::cli
