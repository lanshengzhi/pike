#include "SessionInternal.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace pike::session::detail {
using pike::ai::ToolSchema;

void BranchTools::Fold(const ConversationRecord& record) {
  if (const auto* g = std::get_if<SessionGenesisRecord>(&record);
      g && !initialized)
    Begin(*g);
  else if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(&record);
           initialized && d && d->tool_selection)
    Apply(*d->tool_selection);
}

void BranchTools::Begin(const SessionGenesisRecord& genesis) {
  initialized = true;
  std::unordered_set<std::string_view> seen;
  for (const auto& schema : genesis.frozen_tools) {
    if (schema.name.empty() || !seen.insert(schema.name).second) continue;
    schemas.push_back(schema);
    active.push_back(schema.name);
  }
  if (!genesis.active_tools.empty()) active = genesis.active_tools;
  promoted = genesis.promoted_tools;
}

bool BranchTools::Apply(const ToolSelectionDelta& delta) {
  for (const auto& name : active) {
    if (std::ranges::find(delta.active, name) == delta.active.end())
      removed.push_back(name);
  }
  for (const auto& name : delta.removed) {
    std::erase_if(schemas, [&](const auto& s) { return s.name == name; });
  }
  for (const auto& schema : delta.added) {
    auto it = std::ranges::find(schemas, schema.name, &ToolSchema::name);
    if (it == schemas.end())
      schemas.push_back(schema);
    else
      *it = schema;
  }
  active = delta.active;
  std::unordered_map<std::string_view, std::size_t> order;
  for (const auto& name : active) order.emplace(name, order.size());
  const auto rank = [&](const auto& schema) {
    const auto it = order.find(schema.name);
    return it == order.end() ? order.size() : it->second;
  };
  const bool reordered = !std::ranges::is_sorted(schemas, {}, rank);
  if (reordered) std::ranges::stable_sort(schemas, {}, rank);
  promoted = delta.promoted;
  for (const auto& name : active) std::erase(removed, name);
  return reordered;
}

std::optional<RuntimeContextDeltaRecord> BranchTools::Diff(
    const pike::tools::ToolPipeline& pipeline) const {
  auto current = pipeline.ToolSchemas();
  ToolSelectionDelta delta{.active = pipeline.ActiveToolNames(),
                           .promoted = pipeline.PromotedToolNames()};
  if (schemas == current && active == delta.active &&
      promoted == delta.promoted)
    return std::nullopt;
  for (const auto& old : schemas) {
    if (std::ranges::find(current, old.name, &ToolSchema::name) ==
        current.end())
      delta.removed.push_back(old.name);
  }
  for (const auto& tool : current) {
    const auto it = std::ranges::find(schemas, tool.name, &ToolSchema::name);
    if (it == schemas.end() || *it != tool) delta.added.push_back(tool);
  }
  return RuntimeContextDeltaRecord{.kind = "tool_selection",
                                   .timestamp_ms = NowMs(),
                                   .tool_selection = std::move(delta)};
}

std::optional<BranchTools> ReplayTools(const ConversationHistory& history) {
  BranchTools tools;
  for (const auto* entry : history.ActiveLineage()) tools.Fold(*entry->record);
  if (!tools.initialized) return std::nullopt;
  return tools;
}
void RestoreBranchTools(const ConversationHistory& history,
                        pike::tools::ToolPipeline& pipeline, bool reset) {
  if (auto tools = ReplayTools(history)) {
    pipeline.RestoreToolSelection(*tools);
  } else if (reset)
    pipeline.ResetToolSelection();
}
}  // namespace pike::session::detail
