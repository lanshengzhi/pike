#pragma once

#include "ToolInvocation.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tools::detail {

// The catalog retains definitions across policy changes. Registered is the
// filtered view. Only the ordered active names are materialized.
class ToolSelection {
 public:
  using Names = std::vector<std::string>;
  ToolSelection(ToolSelectionOptions options, CodemodeMode mode);
  void Reset();
  void Reload(std::optional<Names> defaults);
  void Restore(const ToolSelectionState& state);
  void Helpers(bool search, bool codemode);
  void Register(DynamicTool tool);
  bool Remove(std::string_view name, bool suspend = false);
  bool Update(std::string_view name, ToolExposure exposure);
  void Activate(std::span<const std::string> names);
  [[nodiscard]] bool MayDeclareMcpTools(
      const McpServerDefinition& server) const;
  [[nodiscard]] bool MaySelectMcpNamespace(std::string_view server) const;
  [[nodiscard]] bool MaySelectMcpResources() const;
  [[nodiscard]] bool Excluded(std::string_view name) const;
  [[nodiscard]] bool Registered(std::string_view name) const;
  [[nodiscard]] bool Active(std::string_view name) const;
  [[nodiscard]] bool ScriptOnlyMode() const {
    return mode_ == CodemodeMode::kOnly && Active("codemode");
  }
  [[nodiscard]] bool CanDeclareDirectly(std::string_view name,
                                        ToolExposure exposure) const;
  [[nodiscard]] bool Searchable(const DynamicTool& tool) const;
  [[nodiscard]] Status Check(std::string_view name, ToolExposure exposure,
                             CallRoute route) const;
  [[nodiscard]] std::shared_ptr<const DynamicTool> Pin(
      std::string_view name) const;
  [[nodiscard]] const DynamicTool* Find(std::string_view name) const;
  [[nodiscard]] const Names& ActiveNames() const { return active_; }
  [[nodiscard]] const auto& Catalog() const { return catalog_; }
  [[nodiscard]] Names Promoted() const;

 private:
  [[nodiscard]] bool MayMatchNamespacePattern(std::string_view prefix) const;
  [[nodiscard]] bool Matches(std::string_view name) const;
  [[nodiscard]] bool Eligible(std::string_view name,
                              ToolExposure exposure) const;
  [[nodiscard]] bool DefaultDynamic(std::string_view name,
                                    ToolExposure exposure) const;
  [[nodiscard]] bool SelectOnRegistration(std::string_view name,
                                          ToolExposure exposure,
                                          bool promoted) const;
  [[nodiscard]] Names Defaults() const;
  void Deactivate(std::string_view name);
  void OnRegistered(const DynamicTool& tool);
  ToolSelectionOptions options_;
  CodemodeMode mode_;
  std::optional<Names> allow_;
  bool search_{false};
  bool codemode_{false};
  Names active_;
  // Keep recorded positions until asynchronous registration has caught up.
  std::map<std::string, std::size_t, std::less<>> positions_;
  std::size_t next_position_{0};
  Names pending_promotions_;
  Names explicit_additions_;
  Names removed_;
  std::vector<std::shared_ptr<DynamicTool>> catalog_;
  // Keys point into stable, heap-owned catalog entries.
  std::unordered_map<std::string_view, std::shared_ptr<DynamicTool>> index_;
};
}  // namespace pike::tools::detail
