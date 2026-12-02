#include "pike/tools/ToolPipeline.hpp"

#include "BashRender.hpp"
#include "BuiltinFileTools.hpp"
#include "BuiltinSearchTools.hpp"
#include "OutputSpillover.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/StringUtils.hpp"

#include <glaze/glaze.hpp>

#include <array>
#include <limits.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

template <>
struct glz::meta<pike::tools::codemode::SearchToolHitWire> {
  using T = pike::tools::codemode::SearchToolHitWire;
  static constexpr auto value =  // NOLINT(readability-identifier-naming)
      glz::object("name", &T::name, "js_name", &T::js_name, "namespace",
                  &T::namespace_name, "description", &T::description,
                  "exposure", &T::exposure, "read_only", &T::read_only, "score",
                  &T::score);
};

namespace pike::tools {

namespace {

std::string FirstLine(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  const std::size_t nl = text.find('\n');
  std::string_view line =
      nl == std::string_view::npos ? text : text.substr(0, nl);
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  return std::string{line};
}

bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < a.size(); ++i) {
    auto lower = [](unsigned char c) noexcept -> unsigned char {
      return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a')
                                    : c;
    };
    if (lower(static_cast<unsigned char>(a[i])) !=
        lower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::string ResolveDynamicToolNamespace(const DynamicTool& dyn) {
  if (dyn.tool_namespace.has_value() && !dyn.tool_namespace->name.empty()) {
    return dyn.tool_namespace->name;
  }
  const std::string_view name = dyn.schema.name;
  if (name.starts_with("mcp__")) {
    const std::string_view rest = name.substr(5U);
    const std::size_t sep = rest.find("__");
    if (sep != std::string_view::npos && sep > 0U) {
      return std::string{rest.substr(0U, sep)};
    }
  }
  if (detail::IsMcpToolName(name)) {
    return "mcp";
  }
  return "dynamic";
}

bool DynamicToolMatchesNamespace(const DynamicTool& dyn,
                                 std::string_view filter) {
  const std::string canonical = ResolveDynamicToolNamespace(dyn);
  if (EqualsAsciiIgnoreCase(canonical, filter)) {
    return true;
  }
  if (dyn.tool_namespace.has_value()) {
    for (const std::string& alias : dyn.tool_namespace->aliases) {
      if (EqualsAsciiIgnoreCase(alias, filter)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

// ---- ToolPipeline::Impl core ------------------------------------------------

ToolPipeline::Impl::Impl(pike::EventLoop& loop_ref, Config cfg)
    : loop(loop_ref),
      config(std::move(cfg)),
      procs(loop_ref),
      bash_executor(loop_ref, config.bash, config.workspace_root,
                    config.artifacts_dir, std::move(config.output_observer),
                    std::move(config.background_job_started_observer),
                    std::move(config.background_job_completed_observer)),
      codemode_executor(loop_ref, procs, config.codemode, config.workspace_root,
                        config.artifacts_dir,
                        std::move(config.progress_observer)),
      selection(config.selection) {
  ApplyWorkspaceRoot(std::move(config.workspace_root));

  if (!config.initial_active_tools.empty()) {
    SetActiveTools(config.initial_active_tools);
  } else {
    RecomputeActiveTools();
  }
}

ToolPipeline::Impl::~Impl() {
  lifetime.Invalidate();
  auto batches = std::move(active_batches);
  active_batches.clear();
  for (const std::shared_ptr<ActiveBatch>& batch : batches) {
    batch->cancelled = true;
    // Cancel the detached task first so StartBatch callbacks are suppressed
    // during pipeline teardown and active awaiters unwind via RAII; then
    // trigger the CancelSource for any ExecuteBatch callers whose task_op is
    // owned externally.
    batch->task_op.Cancel();
    batch->cancel.Cancel();
  }
}

void ToolPipeline::Impl::ApplyWorkspaceRoot(std::string root) {
  config_error.reset();
  config.workspace_root = std::move(root);
  if (config.workspace_root.empty()) {
    config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "tool pipeline requires a workspace_root");
    bash_executor.UpdateWorkspaceRoot(config.workspace_root);
    codemode_executor.UpdateWorkspaceRoot(config.workspace_root);
    return;
  }
  std::array<char, PATH_MAX> resolved{};
  if (::realpath(config.workspace_root.c_str(), resolved.data()) == nullptr) {
    config_error = pike::MakeError(
        pike::ErrorCode::kInvalidArgument,
        "workspace_root '" + config.workspace_root +
            "' is not an existing directory: " + std::strerror(errno));
    bash_executor.UpdateWorkspaceRoot(config.workspace_root);
    codemode_executor.UpdateWorkspaceRoot(config.workspace_root);
    return;
  }
  config.workspace_root = resolved.data();
  bash_executor.UpdateWorkspaceRoot(config.workspace_root);
  codemode_executor.UpdateWorkspaceRoot(config.workspace_root);
}

const detail::ToolSpec* ToolPipeline::Impl::FindBuiltin(
    std::string_view name) const noexcept {
  return detail::FindTool(name, config.bash.background_tasks_enabled);
}

std::string_view ToolPipeline::Impl::ParametersSchemaFor(
    const detail::ToolSpec& spec) const noexcept {
  return spec.kind == detail::ToolKind::kBash
             ? detail::BashParametersSchema(
                   config.bash.background_tasks_enabled)
             : spec.parameters_schema;
}

const DynamicTool* ToolPipeline::Impl::FindDynamic(
    std::string_view name) const {
  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->schema.name == name) {
      return entry.get();
    }
  }
  return nullptr;
}

DynamicTool* ToolPipeline::Impl::FindDynamicMutable(std::string_view name) {
  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->schema.name == name) {
      return entry.get();
    }
  }
  return nullptr;
}

bool ToolPipeline::Impl::IsExcludedBySelection(std::string_view name) const {
  for (const std::string& pattern : selection.exclude_tools) {
    if (detail::MatchesToolPattern(pattern, name)) {
      return true;
    }
  }
  return false;
}

bool ToolPipeline::Impl::IsExplicitlyDeniedByCliModifiers(
    std::string_view name) const {
  if (!selection.cli_tools.has_value()) {
    return false;
  }
  bool denied = false;
  for (const std::string& entry : *selection.cli_tools) {
    if (pike::config::IsToolModifier(entry) && entry.size() > 1U &&
        detail::MatchesToolPattern(std::string_view{entry}.substr(1U), name)) {
      denied = (entry[0] == '-');
    }
  }
  return denied;
}

bool ToolPipeline::Impl::HasRegisteredTool(std::string_view name) const {
  return FindBuiltin(name) != nullptr || FindDynamic(name) != nullptr;
}

pike::Status ToolPipeline::Impl::CheckNestedVisibility(
    std::string_view name) const {
  if (selection.no_tools) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + std::string{name} + "' is disabled by tool selection");
  }
  if (IsExcludedBySelection(name) || IsExplicitlyDeniedByCliModifiers(name)) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + std::string{name} + "' is excluded by tool selection");
  }
  if (const detail::ToolSpec* spec = FindBuiltin(name)) {
    if (spec->exposure == ToolExposure::kModelOnly) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} +
                            "' is model-only and cannot be called from "
                            "codemode");
    }
    if (spec->exposure == ToolExposure::kHidden) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} + "' is hidden");
    }
    if (selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(spec->name,
                                      config.bash.background_tasks_enabled)) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + std::string{name} + "' is disabled by tool selection");
    }
    if (spec->exposure == ToolExposure::kDirect && !IsActiveTool(spec->name)) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} + "' is not active");
    }
    return pike::Ok();
  }
  if (const DynamicTool* dyn = FindDynamic(name)) {
    if (dyn->exposure == ToolExposure::kModelOnly) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} +
                            "' is model-only and cannot be called from "
                            "codemode");
    }
    if (dyn->exposure == ToolExposure::kHidden) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} + "' is hidden");
    }
    if (dyn->exposure == ToolExposure::kDirect &&
        !IsActiveTool(dyn->schema.name)) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + std::string{name} + "' is not active");
    }
    return pike::Ok();
  }
  return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                    "unknown tool '" + std::string{name} + "'");
}

bool ToolPipeline::Impl::IsNestedToolReadOnly(std::string_view name) const {
  if (const detail::ToolSpec* spec = FindBuiltin(name)) {
    return spec->read_only;
  }
  if (const DynamicTool* dyn = FindDynamic(name)) {
    return dyn->read_only;
  }
  // Unknown tools fail immediately during validation without mutating state.
  return true;
}

std::vector<codemode::CallableToolEntryWire>
ToolPipeline::Impl::CollectCallableToolsForCodemode() const {
  std::vector<codemode::CallableToolEntryWire> entries;
  std::unordered_set<std::string> seen;
  auto try_add = [&](const std::string& name) {
    if (seen.contains(name) || !CheckNestedVisibility(name).has_value()) {
      return;
    }
    seen.insert(name);
    codemode::CallableToolEntryWire entry{
        .raw_name = name,
        .js_name = codemode::NormalizeCodemodeIdentifier(name),
    };
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      entry.namespace_name = "builtin";
      entry.description = FirstLine(spec->description);
      entry.exposure = "direct";
      entry.read_only = spec->read_only;
    } else if (const DynamicTool* dyn = FindDynamic(name)) {
      entry.namespace_name = ResolveDynamicToolNamespace(*dyn);
      entry.description = FirstLine(dyn->schema.description);
      entry.exposure =
          dyn->exposure == ToolExposure::kDeferred ? "deferred" : "direct";
      entry.read_only = dyn->read_only;
    }
    entries.push_back(std::move(entry));
  };
  for (const std::string& name : active_tools) {
    try_add(name);
  }
  for (const std::unique_ptr<DynamicTool>& dyn : dynamic_tools) {
    if (dyn->exposure == ToolExposure::kDeferred) {
      try_add(dyn->schema.name);
    }
  }
  return entries;
}

std::optional<codemode::ToolDeclarationInput>
ToolPipeline::Impl::BuildToolDeclarationInput(std::string_view raw_name) const {
  if (!CheckNestedVisibility(raw_name).has_value()) {
    return std::nullopt;
  }
  if (const detail::ToolSpec* spec = FindBuiltin(raw_name)) {
    const bool is_bash = spec->kind == detail::ToolKind::kBash;
    const std::string_view params =
        is_bash
            ? detail::BashParametersSchema(/*background_tasks_enabled=*/false)
            : ParametersSchemaFor(*spec);
    return codemode::ToolDeclarationInput{
        .raw_name = std::string{spec->name},
        .js_name = codemode::NormalizeCodemodeIdentifier(spec->name),
        .namespace_name = "builtin",
        .description = std::string{spec->description},
        .input_schema_json = std::string{params},
        .output_schema_json = std::nullopt,
        .return_type_override =
            is_bash ? std::optional<std::string>{std::string{
                          codemode::kNestedBashReturnType}}
                    : std::optional<std::string>{std::string{"string"}},
        .is_deferred = false,
        .read_only = spec->read_only,
    };
  }
  if (const DynamicTool* dyn = FindDynamic(raw_name)) {
    return codemode::ToolDeclarationInput{
        .raw_name = dyn->schema.name,
        .js_name = codemode::NormalizeCodemodeIdentifier(dyn->schema.name),
        .namespace_name = ResolveDynamicToolNamespace(*dyn),
        .description = dyn->schema.description,
        .input_schema_json = dyn->schema.parameters_json,
        .output_schema_json = dyn->output_schema_json,
        .return_type_override = std::nullopt,
        .is_deferred = dyn->exposure == ToolExposure::kDeferred,
        .read_only = dyn->read_only,
    };
  }
  return std::nullopt;
}

std::string ToolPipeline::Impl::BuildCodemodeToolDescription() const {
  std::vector<codemode::ToolDeclarationInput> direct_tools;
  for (const std::string& name : active_tools) {
    // Strictly never inline `kDeferred` tools (even if promoted into
    // `active_tools` by `tool_search`) so `codemode`'s frozen schema stays
    // byte-identical across turns (ADR-0012).
    if (const DynamicTool* dyn = FindDynamic(name);
        dyn != nullptr && dyn->exposure == ToolExposure::kDeferred) {
      continue;
    }
    if (auto decl = BuildToolDeclarationInput(name);
        decl.has_value() && !decl->is_deferred) {
      direct_tools.push_back(std::move(*decl));
    }
  }
  return codemode::RenderCodemodeToolDescription(direct_tools);
}

pike::ai::ToolSchema ToolPipeline::Impl::BuildBuiltinToolSchema(
    const detail::ToolSpec& spec) const {
  return pike::ai::ToolSchema{
      .name = std::string{spec.name},
      .description = spec.kind == detail::ToolKind::kCodemode
                         ? BuildCodemodeToolDescription()
                         : std::string{spec.description},
      .parameters_json = std::string{ParametersSchemaFor(spec)},
  };
}

codemode::DiscoverResult ToolPipeline::Impl::HandleCodemodeSearchTools(
    const codemode::DiscoverRequest& req) const {
  constexpr std::size_t kMaxSearchLimit = 50U;
  const std::size_t effective_limit =
      req.limit.has_value()
          ? std::min<std::size_t>(static_cast<std::size_t>(*req.limit),
                                  kMaxSearchLimit)
          : detail::kDefaultToolSearchLimit;
  if (effective_limit == 0U || !pike::HasNonWhitespace(req.query)) {
    return {.ok = true, .is_json = true, .value = "[]"};
  }

  const std::string_view ns_filter =
      req.namespace_filter.has_value() ? pike::TrimAscii(*req.namespace_filter)
                                       : std::string_view{};

  const std::vector<codemode::CallableToolEntryWire> callable =
      CollectCallableToolsForCodemode();
  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string, codemode::CallableToolEntryWire> by_name;
  docs.reserve(callable.size());
  by_name.reserve(callable.size());

  for (const codemode::CallableToolEntryWire& entry : callable) {
    if (const detail::ToolSpec* spec = FindBuiltin(entry.raw_name)) {
      if (!ns_filter.empty() && !EqualsAsciiIgnoreCase("builtin", ns_filter)) {
        continue;
      }
      const std::string_view params =
          spec->kind == detail::ToolKind::kBash
              ? detail::BashParametersSchema(/*background_tasks_enabled=*/false)
              : ParametersSchemaFor(*spec);
      docs.push_back(detail::CreateToolSearchDocument(
          spec->name, spec->description, params, "builtin"));
      by_name.emplace(entry.raw_name, entry);
      continue;
    }
    const DynamicTool* dyn = FindDynamic(entry.raw_name);
    if (dyn == nullptr) {
      continue;
    }
    if (!ns_filter.empty() && !DynamicToolMatchesNamespace(*dyn, ns_filter)) {
      continue;
    }
    std::string_view ns_desc;
    std::string_view ns_instr;
    if (const auto& ns = dyn->tool_namespace; ns.has_value()) {
      ns_desc = ns->description;
      ns_instr = ns->instructions;
    }
    docs.push_back(detail::CreateToolSearchDocument(
        dyn->schema.name, dyn->schema.description, dyn->schema.parameters_json,
        entry.namespace_name, ns_desc, ns_instr));
    by_name.emplace(entry.raw_name, entry);
  }

  const std::vector<detail::ToolSearchMatch> matches =
      detail::RankToolSearch(req.query, docs, effective_limit);
  std::vector<codemode::SearchToolHitWire> hits;
  hits.reserve(matches.size());
  for (const detail::ToolSearchMatch& m : matches) {
    const auto it = by_name.find(m.name);
    if (it == by_name.end()) {
      continue;
    }
    hits.push_back(codemode::SearchToolHitWire{
        .name = it->second.raw_name,
        .js_name = it->second.js_name,
        .namespace_name = it->second.namespace_name,
        .description = it->second.description,
        .exposure = it->second.exposure,
        .read_only = it->second.read_only,
        .score = m.score,
    });
  }

  std::string json;
  if (glz::write_json(hits, json)) {
    return {
        .ok = false,
        .is_json = false,
        .value = "failed to serialize searchTools results",
    };
  }
  return {.ok = true, .is_json = true, .value = std::move(json)};
}

codemode::DiscoverResult ToolPipeline::Impl::HandleCodemodeDescribeTool(
    const codemode::DiscoverRequest& req) const {
  const std::string_view requested = pike::TrimAscii(req.name);
  const std::vector<codemode::CallableToolEntryWire> callable =
      CollectCallableToolsForCodemode();
  std::string resolved_raw;
  for (const codemode::CallableToolEntryWire& entry : callable) {
    if (entry.raw_name == requested) {
      resolved_raw = entry.raw_name;
      break;
    }
  }
  if (resolved_raw.empty()) {
    for (const codemode::CallableToolEntryWire& entry : callable) {
      if (entry.js_name == requested) {
        resolved_raw = entry.raw_name;
        break;
      }
    }
  }
  if (resolved_raw.empty()) {
    return {
        .ok = false,
        .is_json = false,
        .value = "Tool '" + req.name + "' is not available in codemode",
    };
  }
  const auto decl = BuildToolDeclarationInput(resolved_raw);
  if (!decl.has_value()) {
    return {
        .ok = false,
        .is_json = false,
        .value = "Tool '" + req.name + "' is not available in codemode",
    };
  }
  return {
      .ok = true,
      .is_json = false,
      .value = codemode::RenderToolDescription(*decl),
  };
}

codemode::DiscoverResult ToolPipeline::Impl::HandleCodemodeDescribeNamespace(
    const codemode::DiscoverRequest& req) const {
  const std::string_view requested = pike::TrimAscii(req.name);
  const std::vector<codemode::CallableToolEntryWire> callable =
      CollectCallableToolsForCodemode();
  std::vector<codemode::ToolDeclarationInput> matched_tools;
  codemode::NamespaceDeclarationInfo ns_info{};
  std::vector<std::string> available_namespaces;
  std::unordered_set<std::string> seen_namespaces;

  for (const codemode::CallableToolEntryWire& entry : callable) {
    if (!entry.namespace_name.empty() &&
        seen_namespaces.insert(entry.namespace_name).second) {
      available_namespaces.push_back(entry.namespace_name);
    }
    bool matches = false;
    if (FindBuiltin(entry.raw_name) != nullptr) {
      matches = EqualsAsciiIgnoreCase("builtin", requested);
      if (matches && ns_info.name.empty()) {
        ns_info.name = "builtin";
        ns_info.description = "Built-in Pike workspace tools";
      }
    } else if (const DynamicTool* dyn = FindDynamic(entry.raw_name)) {
      matches = DynamicToolMatchesNamespace(*dyn, requested);
      if (matches && ns_info.name.empty()) {
        ns_info.name = entry.namespace_name;
        if (dyn->tool_namespace.has_value()) {
          ns_info.description = dyn->tool_namespace->description;
          ns_info.instructions = dyn->tool_namespace->instructions;
        }
      }
    }
    if (!matches) {
      continue;
    }
    if (auto decl = BuildToolDeclarationInput(entry.raw_name);
        decl.has_value()) {
      matched_tools.push_back(std::move(*decl));
    }
  }

  if (matched_tools.empty()) {
    std::string msg = "Unknown or empty namespace '" + req.name + "'.";
    if (!available_namespaces.empty()) {
      msg += " Available namespaces: ";
      for (std::size_t i = 0U; i < available_namespaces.size(); ++i) {
        if (i > 0U) {
          msg += ", ";
        }
        msg += available_namespaces[i];
      }
    }
    return {.ok = false, .is_json = false, .value = std::move(msg)};
  }
  return {
      .ok = true,
      .is_json = false,
      .value = codemode::RenderNamespaceDescription(ns_info, matched_tools),
  };
}

codemode::DiscoverResult ToolPipeline::Impl::HandleCodemodeDiscover(
    const codemode::DiscoverRequest& req) const {
  if (req.action == "search_tools") {
    return HandleCodemodeSearchTools(req);
  }
  if (req.action == "describe_tool") {
    return HandleCodemodeDescribeTool(req);
  }
  if (req.action == "describe_namespace") {
    return HandleCodemodeDescribeNamespace(req);
  }
  return {
      .ok = false,
      .is_json = false,
      .value = "unsupported discovery action '" + req.action + "'",
  };
}

void ToolPipeline::Impl::SetActiveTools(std::vector<std::string> names) {
  active_tools.clear();
  promoted_tools.clear();
  std::unordered_set<std::string> seen;
  for (std::string& name : names) {
    if (!HasRegisteredTool(name)) {
      continue;
    }
    if (const DynamicTool* dyn = FindDynamic(name);
        dyn != nullptr && dyn->exposure == ToolExposure::kHidden) {
      continue;
    }
    if (seen.insert(name).second) {
      active_tools.push_back(std::move(name));
    }
  }
}

void ToolPipeline::Impl::SyncPromotedTools(std::span<const std::string> names) {
  std::unordered_set<std::string> desired(names.begin(), names.end());
  active_tools.erase(std::remove_if(active_tools.begin(), active_tools.end(),
                                    [&](const std::string& name) {
                                      return promoted_tools.contains(name) &&
                                             !desired.contains(name);
                                    }),
                     active_tools.end());
  std::unordered_set<std::string> next_promoted;
  for (const std::string& name : promoted_tools) {
    if (desired.contains(name)) {
      next_promoted.insert(name);
    }
  }
  std::unordered_set<std::string> existing(active_tools.begin(),
                                           active_tools.end());
  for (const std::string& name : names) {
    if (existing.contains(name)) {
      continue;
    }
    const DynamicTool* dyn = FindDynamic(name);
    if (FindBuiltin(name) != nullptr ||
        (dyn != nullptr && dyn->exposure != ToolExposure::kHidden)) {
      active_tools.push_back(name);
      existing.insert(name);
      next_promoted.insert(name);
    }
  }
  promoted_tools = std::move(next_promoted);
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ActivateTools(
    std::span<const std::string> names) {
  std::vector<pike::ai::ToolSchema> added;
  std::unordered_set<std::string> existing(active_tools.begin(),
                                           active_tools.end());
  for (const std::string& name : names) {
    if (existing.contains(name)) {
      continue;
    }
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      active_tools.push_back(name);
      existing.insert(name);
      added.push_back(BuildBuiltinToolSchema(*spec));
    } else if (const DynamicTool* dyn = FindDynamic(name)) {
      if (dyn->exposure == ToolExposure::kHidden) {
        continue;
      }
      active_tools.push_back(name);
      existing.insert(name);
      added.push_back(dyn->schema);
    }
  }
  if (!added.empty() && config.tools_activated_observer) {
    config.tools_activated_observer(added);
  }
  return added;
}

std::vector<std::string> ToolPipeline::Impl::ResolveCliToolsAllowlist(
    const std::vector<std::string>& cli) const {
  // Allowlist with `*` glob support. Keeps direct MCP tools unless an
  // entry starts with `mcp__`.
  const bool mentions_mcp =
      std::any_of(cli.begin(), cli.end(),
                  [](const std::string& e) { return e.starts_with("mcp__"); });
  auto matches_any = [&](std::string_view candidate) {
    for (const std::string& entry : cli) {
      if (!pike::config::IsToolModifier(entry) &&
          detail::MatchesToolPattern(entry, candidate)) {
        return true;
      }
    }
    return false;
  };
  std::vector<std::string> result;
  for (const detail::ToolSpec& spec : detail::BuiltinToolSpecs()) {
    if (spec.requires_background_tasks &&
        !config.bash.background_tasks_enabled) {
      continue;
    }
    if (selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(spec.name,
                                      config.bash.background_tasks_enabled)) {
      continue;
    }
    if (matches_any(spec.name)) {
      result.emplace_back(spec.name);
    }
  }
  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->exposure == ToolExposure::kHidden) {
      continue;
    }
    const bool keep_direct_mcp = !mentions_mcp &&
                                 entry->exposure == ToolExposure::kDirect &&
                                 detail::IsMcpToolName(entry->schema.name);
    if (matches_any(entry->schema.name) || keep_direct_mcp) {
      result.push_back(entry->schema.name);
    }
  }
  return pike::config::ApplyToolModifiers(result, cli);
}

void ToolPipeline::Impl::RecomputeActiveTools() {
  if (selection.no_tools) {
    active_tools.clear();
    return;
  }

  // 1. Base built-in defaults or `config.json` `default_tools`.
  std::vector<std::string> base;
  if (!selection.no_builtin_tools) {
    if (selection.settings_default_tools.has_value()) {
      base = ResolveDefaultTools(*selection.settings_default_tools,
                                 config.bash.background_tasks_enabled);
    } else {
      for (const std::string_view name : detail::DefaultActiveToolNames(
               config.bash.background_tasks_enabled)) {
        base.emplace_back(name);
      }
    }
  }

  // 2. Include direct dynamic (MCP) tools by default.
  std::vector<std::string> direct_dynamic;
  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->exposure == ToolExposure::kDirect) {
      direct_dynamic.push_back(entry->schema.name);
    }
  }

  std::vector<std::string> result;
  if (selection.cli_tools.has_value() && !selection.cli_tools->empty()) {
    const auto& cli = *selection.cli_tools;
    const bool all_modifiers = std::all_of(
        cli.begin(), cli.end(),
        [](const std::string& e) { return pike::config::IsToolModifier(e); });
    if (all_modifiers) {
      result = std::move(base);
      for (const std::string& d : direct_dynamic) {
        result.push_back(d);
      }
      result = pike::config::ApplyToolModifiers(result, cli);
    } else {
      result = ResolveCliToolsAllowlist(cli);
    }
  } else {
    result = std::move(base);
    for (const std::string& d : direct_dynamic) {
      result.push_back(d);
    }
  }

  // 3. Apply `--exclude-tools` denylist across all tools.
  result.erase(std::remove_if(result.begin(), result.end(),
                              [this](const std::string& name) {
                                return IsExcludedBySelection(name);
                              }),
               result.end());

  SetActiveTools(std::move(result));
}

void ToolPipeline::Impl::ApplyMcpAutoActivation(bool has_deferred_mcp) {
  if (selection.no_tools) {
    return;
  }
  if (has_deferred_mcp && !IsExcludedBySelection("tool_search")) {
    const std::string tool_search = "tool_search";
    (void)ActivateTools(std::span<const std::string>{&tool_search, 1});
  }
}

bool ToolPipeline::Impl::IsActiveTool(std::string_view name) const {
  return std::any_of(active_tools.begin(), active_tools.end(),
                     [name](const std::string& n) { return n == name; });
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ToolSchemas() const {
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(active_tools.size());
  for (const std::string& name : active_tools) {
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      schemas.push_back(BuildBuiltinToolSchema(*spec));
    } else if (const DynamicTool* dyn = FindDynamic(name)) {
      if (dyn->exposure == ToolExposure::kHidden) {
        continue;
      }
      schemas.push_back(dyn->schema);
    }
  }
  return schemas;
}

// ---- Stage 1: Validate ----

pike::Result<detail::ValidatedCall> ToolPipeline::Impl::Validate(
    const ToolCallRequest& call) const {
  const detail::ToolSpec* spec = FindBuiltin(call.name);
  if (spec == nullptr) {
    const DynamicTool* dynamic = FindDynamic(call.name);
    if (dynamic == nullptr) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "unknown tool '" + call.name + "'");
    }
    if (dynamic->exposure == ToolExposure::kHidden) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + call.name + "' is hidden");
    }
    PIKE_TRY(detail::ValidateDynamicArgumentsJson(call.name, call.arguments));
    return detail::ValidatedCall{.request = call,
                                 .spec = nullptr,
                                 .dynamic = dynamic,
                                 .args = detail::ReadArgs{}};
  }
  PIKE_ASSIGN_OR_RETURN(
      detail::ValidatedArgs args,
      detail::ValidateBuiltinArguments(
          spec->kind, call,
          detail::BuiltinValidationOptions{
              .background_tasks_enabled = config.bash.background_tasks_enabled,
          }));
  return detail::ValidatedCall{
      .request = call, .spec = spec, .args = std::move(args)};
}

// ---- Stage 2: Resolve ----
// Path normalization, tilde expansion, relative-to-cwd resolution, and
// regular-file checks.

pike::Status ToolPipeline::Impl::ResolveCallTargets(
    detail::ValidatedCall& call) const {
  if (call.spec == nullptr) {
    return pike::Ok();
  }
  auto resolve_target = [&](std::string_view raw_path) -> pike::Status {
    PIKE_ASSIGN_OR_RETURN(
        call.resolved_path,
        pike::ResolvePathToCwd(raw_path, config.workspace_root));
    return pike::Ok();
  };

  switch (call.spec->kind) {
    case detail::ToolKind::kRead: {
      const std::string& raw_path = std::get<detail::ReadArgs>(call.args).path;
      return resolve_target(raw_path);
    }
    case detail::ToolKind::kWrite:
    case detail::ToolKind::kEdit: {
      const std::string& raw_path =
          call.spec->kind == detail::ToolKind::kWrite
              ? std::get<detail::WriteArgs>(call.args).path
              : std::get<detail::EditArgs>(call.args).path;
      PIKE_TRY(resolve_target(raw_path));
      PIKE_ASSIGN_OR_RETURN(
          call.authorized_identity,
          detail::InspectFileTarget(call.resolved_path, raw_path));
      return pike::Ok();
    }
    case detail::ToolKind::kGrep: {
      const auto& g = std::get<detail::GrepParams>(call.args);
      const std::string_view p = (g.path.has_value() && !g.path->empty())
                                     ? std::string_view{*g.path}
                                     : std::string_view{"."};
      return resolve_target(p);
    }
    case detail::ToolKind::kFind: {
      const auto& f = std::get<detail::FindParams>(call.args);
      const std::string_view p = (f.path.has_value() && !f.path->empty())
                                     ? std::string_view{*f.path}
                                     : std::string_view{"."};
      return resolve_target(p);
    }
    case detail::ToolKind::kLs: {
      const auto& l = std::get<detail::LsParams>(call.args);
      const std::string_view p = (l.path.has_value() && !l.path->empty())
                                     ? std::string_view{*l.path}
                                     : std::string_view{"."};
      return resolve_target(p);
    }
    case detail::ToolKind::kBash:
    case detail::ToolKind::kBashStop:
    case detail::ToolKind::kToolSearch:
    case detail::ToolKind::kCodemode:
      return pike::Ok();
  }
  return pike::Ok();
}

ToolOutcome ToolPipeline::Impl::ExecuteToolSearch(
    const ToolCallRequest& request, const detail::ToolSearchArgs& args) {
  std::unordered_set<std::string> active_set(active_tools.begin(),
                                             active_tools.end());
  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string, std::string> descriptions;

  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->exposure != ToolExposure::kDeferred ||
        active_set.contains(entry->schema.name)) {
      continue;
    }
    if (IsExcludedBySelection(entry->schema.name)) {
      continue;
    }
    std::string_view ns_name;
    std::string_view ns_desc;
    std::string_view ns_instr;
    if (const auto& ns = entry->tool_namespace; ns.has_value()) {
      ns_name = ns->name;
      ns_desc = ns->description;
      ns_instr = ns->instructions;
    }
    docs.push_back(detail::CreateToolSearchDocument(
        entry->schema.name, entry->schema.description,
        entry->schema.parameters_json, ns_name, ns_desc, ns_instr));
    descriptions.emplace(entry->schema.name, entry->schema.description);
  }

  const std::vector<detail::ToolSearchMatch> matches = detail::RankToolSearch(
      args.query, docs, static_cast<std::size_t>(args.limit));
  if (matches.empty()) {
    return detail::OkOutcome(request, "No matching tools found.");
  }

  std::vector<std::string> matched_names;
  matched_names.reserve(matches.size());
  for (const auto& m : matches) {
    matched_names.push_back(m.name);
  }
  const std::vector<pike::ai::ToolSchema> activated =
      ActivateTools(matched_names);
  for (const pike::ai::ToolSchema& schema : activated) {
    promoted_tools.insert(schema.name);
  }

  std::string out = "Loaded " + std::to_string(matches.size()) + " tool" +
                    (matches.size() == 1 ? "" : "s") +
                    ". They are available from your next call:";
  for (const auto& m : matches) {
    out += "\n- " + m.name + ": " + FirstLine(descriptions[m.name]);
  }
  return detail::OkOutcome(request, std::move(out));
}

void ToolPipeline::Impl::Notify(const ToolCallRequest& request,
                                ToolPipeline::ExecutionPhase phase) {
  if (config.observer) {
    config.observer(request, phase);
  }
}

const BashSessionEnv& ToolPipeline::Impl::ResolveBashSessionEnv(
    const ToolBatchContext& context) const noexcept {
  return context.bash_session_env.has_value() ? *context.bash_session_env
                                              : config.bash_session_env;
}

namespace {

using SingleToolCallback = std::move_only_function<void(ToolOutcome)>;

ToolOutcome CancelledOutcome(const ToolCallRequest& req) {
  return detail::FailOutcome(
      req, pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
}

std::vector<ToolOutcome> CancelledOutcomes(
    std::span<const ToolCallRequest> calls) {
  std::vector<ToolOutcome> out;
  out.reserve(calls.size());
  for (const ToolCallRequest& req : calls) {
    out.push_back(CancelledOutcome(req));
  }
  return out;
}

ToolOutcome UnwrapOffloadedOutcome(const ToolCallRequest& req,
                                   pike::Result<ToolOutcome> res) {
  if (res.has_value()) {
    return std::move(*res);
  }
  if (res.error().code == pike::ErrorCode::kCancelled) {
    return CancelledOutcome(req);
  }
  return detail::FailOutcome(req, std::move(res.error()));
}

ToolOutcome DynamicResultToOutcome(const ToolCallRequest& req,
                                   pike::Result<DynamicToolResult> res) {
  if (!res.has_value()) {
    if (res.error().code == pike::ErrorCode::kCancelled) {
      return CancelledOutcome(req);
    }
    return detail::FailOutcome(req, std::move(res.error()));
  }
  if (res->is_error) {
    ToolOutcome fail = detail::FailOutcome(
        req,
        pike::MakeError(pike::ErrorCode::kToolExecutionFailed, res->content),
        res->content);
    fail.content_blocks = std::move(res->content_blocks);
    fail.structured_json = std::move(res->structured_json);
    return fail;
  }
  ToolOutcome ok = detail::OkOutcome(req, std::move(res->content));
  ok.content_blocks = std::move(res->content_blocks);
  ok.structured_json = std::move(res->structured_json);
  return ok;
}

bool IsReadOnlyCall(const detail::ValidatedCall& call) noexcept {
  if (call.spec != nullptr) {
    return call.spec->read_only;
  }
  return call.dynamic != nullptr && call.dynamic->read_only;
}

enum class AsyncCancelMode : std::uint8_t {
  kImmediate = 0,
  kGracefulSettle,
};

// Reusable coroutine awaiter bridging any `pike::AsyncOp`-returning tool
// starter (`DynamicTool::start`, `ProcDriver::Spawn`, `StartGrep`/`StartFind`)
// with `CancelToken` propagation and RAII destructor cancellation.
template <typename StartFn>
class AsyncToolAwaiter {
 public:
  AsyncToolAwaiter(ToolCallRequest request, StartFn start_fn,
                   pike::CancelToken token,
                   AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate)
      : request_(std::move(request)),
        start_fn_(std::move(start_fn)),
        token_(std::move(token)),
        cancel_mode_(cancel_mode) {}

  AsyncToolAwaiter(const AsyncToolAwaiter&) = delete;
  AsyncToolAwaiter& operator=(const AsyncToolAwaiter&) = delete;
  AsyncToolAwaiter(AsyncToolAwaiter&&) = delete;
  AsyncToolAwaiter& operator=(AsyncToolAwaiter&&) = delete;

  ~AsyncToolAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      state_->detached = true;
      state_->awaiting = {};
      if (!state_->done) {
        state_->done = true;
        pike::AsyncOp inner = std::move(state_->op);
        state_->op = {};
        inner.Cancel();
      }
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_ = CancelledOutcome(request_);
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->request = request_;
    state->awaiting = awaiting;
    state->cancel_mode = cancel_mode_;
    state->suspending = true;
    state_ = state;

    pike::AsyncOp op = start_fn_([state](ToolOutcome outcome) {
      if (state->done) {
        return;
      }
      state->done = true;
      state->op = {};
      state->outcome.emplace(std::move(outcome));
      if (!state->suspending && !state->detached && state->awaiting) {
        const auto handle = std::exchange(state->awaiting, {});
        handle.resume();
      }
    });

    if (state->done) {
      state->suspending = false;
      return false;
    }

    state->op = std::move(op);
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        if (state->done || state->detached) {
          return;
        }
        if (state->cancel_mode == AsyncCancelMode::kGracefulSettle) {
          if (state->cancel_requested) {
            return;
          }
          state->cancel_requested = true;
          pike::AsyncOp inner = std::move(state->op);
          state->op = {};
          inner.Cancel();
          return;
        }
        state->done = true;
        state->outcome.emplace(CancelledOutcome(state->request));
        pike::AsyncOp inner = std::move(state->op);
        state->op = {};
        inner.Cancel();
        if (!state->suspending && !state->detached && state->awaiting) {
          const auto handle = std::exchange(state->awaiting, {});
          handle.resume();
        }
      });
    }

    state->suspending = false;
    if (state->done) {
      cancel_reg_.Reset();
      return false;
    }
    return true;
  }

  [[nodiscard]] ToolOutcome await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr && state_->outcome.has_value()) {
      return std::move(*state_->outcome);
    }
    if (immediate_.has_value()) {
      return std::move(*immediate_);
    }
    return CancelledOutcome(request_);
  }

 private:
  struct SharedState {
    ToolCallRequest request{};
    std::coroutine_handle<> awaiting{};
    pike::AsyncOp op{};
    std::optional<ToolOutcome> outcome{};
    AsyncCancelMode cancel_mode{AsyncCancelMode::kImmediate};
    bool suspending{false};
    bool done{false};
    bool detached{false};
    bool cancel_requested{false};
  };

  ToolCallRequest request_;
  StartFn start_fn_;
  pike::CancelToken token_;
  AsyncCancelMode cancel_mode_{AsyncCancelMode::kImmediate};
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
  std::optional<ToolOutcome> immediate_{};
};

template <typename StartFn>
auto AwaitAsyncTool(ToolCallRequest request, StartFn&& start_fn,
                    pike::CancelToken token,
                    AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate) {
  return AsyncToolAwaiter<std::decay_t<StartFn>>{
      std::move(request), std::forward<StartFn>(start_fn), std::move(token),
      cancel_mode};
}

template <typename WorkFn>
pike::Task<ToolOutcome> RunMaybeOffloaded(pike::OffloadPool* pool,
                                          ToolCallRequest req,
                                          pike::CancelToken token,
                                          WorkFn work) {
  if (pool == nullptr) {
    co_return UnwrapOffloadedOutcome(req, work());
  }
  pike::Result<ToolOutcome> res =
      co_await pool->Run(std::move(work), std::move(token));
  co_return UnwrapOffloadedOutcome(req, std::move(res));
}

template <typename StartFn>
class AsyncRawBashAwaiter {
 public:
  AsyncRawBashAwaiter(StartFn start_fn, pike::CancelToken token)
      : start_fn_(std::move(start_fn)), token_(std::move(token)) {}

  AsyncRawBashAwaiter(const AsyncRawBashAwaiter&) = delete;
  AsyncRawBashAwaiter& operator=(const AsyncRawBashAwaiter&) = delete;
  AsyncRawBashAwaiter(AsyncRawBashAwaiter&&) = delete;
  AsyncRawBashAwaiter& operator=(AsyncRawBashAwaiter&&) = delete;

  ~AsyncRawBashAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      state_->detached = true;
      state_->awaiting = {};
      if (!state_->done) {
        state_->done = true;
        pike::AsyncOp inner = std::move(state_->op);
        state_->op = {};
        inner.Cancel();
      }
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_ = bash_kernel::BashOutcome{
          .stop = bash_kernel::Aborted{.still_stopping = false}};
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    pike::AsyncOp op =
        start_fn_([state](pike::Result<bash_kernel::BashOutcome> res) {
          if (state->done) {
            return;
          }
          state->done = true;
          state->op = {};
          state->result.emplace(std::move(res));
          if (!state->suspending && !state->detached && state->awaiting) {
            const auto handle = std::exchange(state->awaiting, {});
            handle.resume();
          }
        });

    if (state->done) {
      state->suspending = false;
      return false;
    }

    state->op = std::move(op);
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        if (state->done || state->detached || state->cancel_requested) {
          return;
        }
        state->cancel_requested = true;
        pike::AsyncOp inner = std::move(state->op);
        state->op = {};
        inner.Cancel();
      });
    }

    state->suspending = false;
    if (state->done) {
      cancel_reg_.Reset();
      return false;
    }
    return true;
  }

  [[nodiscard]] pike::Result<bash_kernel::BashOutcome> await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr && state_->result.has_value()) {
      return std::move(*state_->result);
    }
    if (immediate_.has_value()) {
      return std::move(*immediate_);
    }
    return bash_kernel::BashOutcome{
        .stop = bash_kernel::Aborted{.still_stopping = false}};
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    pike::AsyncOp op{};
    std::optional<pike::Result<bash_kernel::BashOutcome>> result{};
    bool suspending{false};
    bool done{false};
    bool detached{false};
    bool cancel_requested{false};
  };

  StartFn start_fn_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
  std::optional<pike::Result<bash_kernel::BashOutcome>> immediate_{};
};

template <typename StartFn>
auto AwaitRawBash(StartFn&& start_fn, pike::CancelToken token) {
  return AsyncRawBashAwaiter<std::decay_t<StartFn>>{
      std::forward<StartFn>(start_fn), std::move(token)};
}

std::string FormatToolErrorForScript(const ToolOutcome& outcome) {
  if (outcome.error_presentation == ToolErrorPresentation::kToolRenderedBody &&
      !outcome.content.empty()) {
    return outcome.content;
  }
  if (!outcome.error.message.empty()) {
    return outcome.error.message;
  }
  if (!outcome.content.empty()) {
    return outcome.content;
  }
  return "tool '" + outcome.name + "' failed";
}

codemode::NestedCallResult MapBashOutcomeForScript(
    pike::Result<bash_kernel::BashOutcome> res) {
  if (!res.has_value()) {
    return codemode::NestedCallResult{
        .ok = false,
        .is_json = false,
        .value = res.error().message,
    };
  }
  const bash_kernel::BashOutcome& outcome = *res;
  auto serialize_resolved = [&](int exit_code, std::string_view stop_name) {
    codemode::NestedBashResultWire wire{
        .output = outcome.output.body,
        .exit_code = exit_code,
        .execution_stop = std::string{stop_name},
        .truncated = outcome.output.truncated,
        .spill_path = (outcome.output.spill_path.has_value() &&
                       !outcome.output.spill_path->empty())
                          ? outcome.output.spill_path
                          : std::nullopt,
        .wall_time_ms = outcome.wall_time_ms,
    };
    std::string json;
    constexpr glz::opts kOpts{.skip_null_members = true};
    if (glz::write<kOpts>(wire, json)) {
      return codemode::NestedCallResult{
          .ok = false,
          .is_json = false,
          .value = "bash: failed to serialize script result",
      };
    }
    return codemode::NestedCallResult{
        .ok = true,
        .is_json = true,
        .value = std::move(json),
    };
  };

  return std::visit(
      [&](const auto& s) -> codemode::NestedCallResult {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, bash_kernel::Exited>) {
          return serialize_resolved(s.exit_code, "exited");
        } else if constexpr (std::same_as<T, bash_kernel::OrphanedPipe>) {
          return serialize_resolved(s.shell_exit_code, "orphaned_pipe");
        } else if constexpr (std::same_as<T, bash_kernel::TimedOut>) {
          const std::uint64_t ms =
              s.timeout_ms > 0U ? s.timeout_ms
                                : outcome.foreground_timeout_ms.value_or(0U);
          std::string msg = "Command timed out after " +
                            bash_kernel::FormatDurationSeconds(ms);
          if (!outcome.output.body.empty()) {
            msg += "\n" + outcome.output.body;
          }
          return {.ok = false, .is_json = false, .value = std::move(msg)};
        } else if constexpr (std::same_as<T, bash_kernel::Aborted>) {
          return {.ok = false, .is_json = false, .value = "Command aborted"};
        } else if constexpr (std::same_as<T, bash_kernel::SpawnFailed>) {
          return {
              .ok = false,
              .is_json = false,
              .value = s.detail.empty() ? std::string{"bash: failed to spawn "
                                                      "subprocess"}
                                        : s.detail,
          };
        } else if constexpr (std::same_as<T, bash_kernel::Signaled>) {
          const std::string sig_name = !s.signal_name.empty()
                                           ? s.signal_name
                                           : bash_kernel::SignalName(s.signal);
          return {
              .ok = false,
              .is_json = false,
              .value = "Command terminated by signal " + sig_name + " (" +
                       std::to_string(128 + s.signal) + ")",
          };
        } else if constexpr (std::same_as<T, bash_kernel::Detached>) {
          return {
              .ok = false,
              .is_json = false,
              .value = "nested bash cannot detach into background jobs",
          };
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      outcome.stop);
}

}  // namespace

pike::Task<ToolOutcome> ToolPipeline::Impl::RunDynamicTool(
    Impl* impl, const detail::ValidatedCall& call, pike::CancelToken token) {
  const DynamicTool* dynamic = impl->FindDynamic(call.request.name);
  if (dynamic == nullptr || !dynamic->start) {
    co_return detail::FailOutcome(
        call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                      "dynamic tool '" + call.request.name +
                                          "' has no registry entry"));
  }
  auto start_fn = dynamic->start;
  const ToolCallRequest req = call.request;
  co_return co_await AwaitAsyncTool(
      req,
      [start_fn = std::move(start_fn),
       req](SingleToolCallback done) mutable -> pike::AsyncOp {
        return start_fn(req, [req, done = std::move(done)](
                                 pike::Result<DynamicToolResult> res) mutable {
          if (done) {
            done(DynamicResultToOutcome(req, std::move(res)));
          }
        });
      },
      std::move(token));
}

pike::Task<ToolOutcome> ToolPipeline::Impl::RunSearchTool(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env, pike::CancelToken token) {
  Impl* impl = owner.Get();
  if (impl == nullptr) {
    co_return CancelledOutcome(call.request);
  }
  const bool is_grep = (call.spec->kind == detail::ToolKind::kGrep);
  const ToolCallRequest req = call.request;
  const std::string session_id_copy = bash_env.session_id;
  ToolOutcome outcome = co_await AwaitAsyncTool(
      req,
      [impl, &call, is_grep, req](SingleToolCallback done) -> pike::AsyncOp {
        auto finish = [req, done = std::move(done)](
                          pike::Result<std::string> res) mutable {
          if (!done) {
            return;
          }
          if (res.has_value()) {
            done(detail::OkOutcome(req, std::move(*res)));
          } else if (res.error().code == pike::ErrorCode::kCancelled) {
            done(CancelledOutcome(req));
          } else {
            done(detail::FailOutcome(req, std::move(res.error())));
          }
        };
        return is_grep
                   ? detail::StartGrep(impl->loop, impl->procs,
                                       std::get<detail::GrepParams>(call.args),
                                       call.resolved_path, std::move(finish),
                                       impl->config.offload_pool)
                   : detail::StartFind(impl->loop, impl->procs,
                                       std::get<detail::FindParams>(call.args),
                                       call.resolved_path, std::move(finish),
                                       impl->config.offload_pool);
      },
      std::move(token));
  if (Impl* cur = owner.Get(); cur != nullptr && outcome.success && is_grep) {
    detail::MaybeSpillToolOutput(outcome, outcome.content, cur->config,
                                 session_id_copy);
  }
  co_return outcome;
}

pike::Task<ToolOutcome> ToolPipeline::Impl::RunToolBody(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
    pike::CancelToken token) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcome(call.request);
  }
  if (call.spec == nullptr) {
    co_return co_await RunDynamicTool(impl, call, std::move(token));
  }

  pike::OffloadPool* pool = impl->config.offload_pool;
  switch (call.spec->kind) {
    case detail::ToolKind::kRead: {
      pike::CancelToken stop_token = token;
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = std::get<detail::ReadArgs>(call.args),
           resolved = call.resolved_path,
           read_options = std::move(read_options),
           stop_token = std::move(stop_token)]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteRead(req, args, resolved, read_options,
                                       stop_token);
          });
    }

    case detail::ToolKind::kLs:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, resolved = call.resolved_path,
           limit = std::get<detail::LsParams>(call.args).limit]()
              -> pike::Result<ToolOutcome> {
            auto ls_res = detail::ExecuteLs(resolved, limit);
            return ls_res.has_value()
                       ? detail::OkOutcome(req, std::move(*ls_res))
                       : detail::FailOutcome(req, std::move(ls_res.error()));
          });

    case detail::ToolKind::kWrite:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = std::get<detail::WriteArgs>(call.args),
           resolved = call.resolved_path,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteWrite(req, args, resolved, auth_id);
          });

    case detail::ToolKind::kEdit:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = std::get<detail::EditArgs>(call.args),
           resolved = call.resolved_path,
           max_read = impl->config.max_read_bytes,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteEdit(req, args, resolved, max_read, auth_id);
          });

    case detail::ToolKind::kToolSearch:
      co_return impl->ExecuteToolSearch(
          call.request, std::get<detail::ToolSearchArgs>(call.args));

    case detail::ToolKind::kCodemode: {
      const std::string parent_id = call.request.id;
      co_return co_await AwaitAsyncTool(
          call.request,
          [owner = std::move(owner), &call, parent_id,
           bash_env](SingleToolCallback done) -> pike::AsyncOp {
            Impl* cur = owner.Get();
            if (cur == nullptr) {
              if (done) {
                done(CancelledOutcome(call.request));
              }
              return {};
            }
            codemode::NestedCallHost host =
                cur->BuildCodemodeHost(parent_id, bash_env);
            return cur->codemode_executor.StartScript(
                call.request, std::get<detail::CodemodeArgs>(call.args),
                bash_env.session_id, std::move(host), std::move(done));
          },
          std::move(token), AsyncCancelMode::kGracefulSettle);
    }

    case detail::ToolKind::kGrep:
    case detail::ToolKind::kFind:
      co_return co_await RunSearchTool(std::move(owner), call, bash_env,
                                       std::move(token));

    case detail::ToolKind::kBash:
      co_return co_await AwaitAsyncTool(
          call.request,
          [owner = std::move(owner), &call,
           &bash_env](SingleToolCallback done) -> pike::AsyncOp {
            Impl* cur = owner.Get();
            if (cur == nullptr) {
              if (done) {
                done(CancelledOutcome(call.request));
              }
              return {};
            }
            return cur->bash_executor.StartBash(
                call.request, std::get<detail::BashArgs>(call.args), bash_env,
                std::move(done));
          },
          std::move(token), AsyncCancelMode::kGracefulSettle);

    case detail::ToolKind::kBashStop: {
      const auto& stop_args = std::get<detail::BashStopArgs>(call.args);
      const ToolCallRequest req = call.request;
      const std::string target_id = stop_args.id;
      co_return co_await AwaitAsyncTool(
          req,
          [owner = std::move(owner), req,
           target_id](SingleToolCallback done) -> pike::AsyncOp {
            Impl* cur = owner.Get();
            if (cur == nullptr) {
              if (done) {
                done(CancelledOutcome(req));
              }
              return {};
            }
            return cur->bash_executor.StartStopJob(
                target_id, [req, done = std::move(done)](
                               pike::Result<detail::BashExecutor::StopResult>
                                   res) mutable {
                  if (!done) {
                    return;
                  }
                  if (!res.has_value()) {
                    done(detail::FailOutcome(req, std::move(res.error())));
                    return;
                  }
                  done(bash_kernel::RenderBashStopToolOutcome(
                      req, res->completed, res->already_finished));
                });
          },
          std::move(token));
    }
  }
  co_return detail::FailOutcome(
      call.request,
      pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"));
}

pike::Task<ToolOutcome> ToolPipeline::Impl::ExecuteSingleCall(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
    pike::CancelToken token) {
  const ToolCallRequest req = call.request;
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcome(req);
  }
  impl->Notify(req, ToolPipeline::ExecutionPhase::kStarted);
  if (!owner.Alive()) {
    co_return CancelledOutcome(req);
  }
  ToolOutcome outcome =
      token.IsCancelled()
          ? CancelledOutcome(req)
          : co_await RunToolBody(owner, call, bash_env, std::move(read_options),
                                 token);
  if (Impl* cur = owner.Get()) {
    cur->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
  }
  co_return outcome;
}

pike::Task<codemode::NestedCallResult>
ToolPipeline::Impl::ExecuteNestedCallCoroutine(pike::WeakHandle<Impl> owner,
                                               ToolCallRequest req,
                                               BashSessionEnv bash_env,
                                               pike::CancelToken token) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return codemode::NestedCallResult{
        .ok = false, .is_json = false, .value = "Operation aborted"};
  }
  if (const std::optional<pike::Error>& cfg_err = impl->config_error;
      cfg_err.has_value()) {
    co_return codemode::NestedCallResult{
        .ok = false, .is_json = false, .value = cfg_err->message};
  }
  if (const pike::Status vis = impl->CheckNestedVisibility(req.name);
      !vis.has_value()) {
    co_return codemode::NestedCallResult{
        .ok = false, .is_json = false, .value = vis.error().message};
  }

  detail::ValidatedCall validated{};
  bool has_output_schema = false;
  if (const detail::ToolSpec* spec = impl->FindBuiltin(req.name)) {
    auto checked =
        detail::ValidateBuiltinArguments(spec->kind, req,
                                         detail::BuiltinValidationOptions{
                                             .background_tasks_enabled = false,
                                         });
    if (!checked.has_value()) {
      co_return codemode::NestedCallResult{
          .ok = false, .is_json = false, .value = checked.error().message};
    }
    validated = detail::ValidatedCall{
        .request = req, .spec = spec, .args = std::move(*checked)};
  } else if (const DynamicTool* dyn = impl->FindDynamic(req.name)) {
    if (const pike::Status arg_ok =
            detail::ValidateDynamicArgumentsJson(req.name, req.arguments);
        !arg_ok.has_value()) {
      co_return codemode::NestedCallResult{
          .ok = false, .is_json = false, .value = arg_ok.error().message};
    }
    has_output_schema = dyn->output_schema_json.has_value() &&
                        !pike::TrimAscii(*dyn->output_schema_json).empty();
    validated = detail::ValidatedCall{
        .request = req,
        .spec = nullptr,
        .dynamic = dyn,
        .args = detail::ReadArgs{},
    };
  } else {
    co_return codemode::NestedCallResult{
        .ok = false,
        .is_json = false,
        .value = "unknown tool '" + req.name + "'",
    };
  }

  if (const pike::Status resolved = impl->ResolveCallTargets(validated);
      !resolved.has_value()) {
    co_return codemode::NestedCallResult{
        .ok = false, .is_json = false, .value = resolved.error().message};
  }

  // Nested `bash` runs with `background_tasks_enabled = false`, suppressed
  // top-level `OutputObserver`, elevated 1 MiB output budget, and structured
  // programmatic return contract (ADR-0012).
  if (validated.spec != nullptr &&
      validated.spec->kind == detail::ToolKind::kBash) {
    const detail::BashArgs bash_args =
        std::get<detail::BashArgs>(validated.args);
    const bash_kernel::BashBudget nested_budget{
        .max_lines = codemode::kNestedBashMaxOutputBytes,
        .max_chars = codemode::kNestedBashMaxOutputBytes,
        .max_est_tokens = codemode::kNestedBashMaxOutputBytes,
        .per_line_cap = codemode::kNestedBashMaxOutputBytes,
    };
    pike::Result<bash_kernel::BashOutcome> bash_res = co_await AwaitRawBash(
        [owner, req, bash_args, bash_env, nested_budget](
            detail::BashExecutor::RawBashCallback done) -> pike::AsyncOp {
          Impl* cur = owner.Get();
          if (cur == nullptr) {
            if (done) {
              done(bash_kernel::BashOutcome{
                  .stop = bash_kernel::Aborted{.still_stopping = false}});
            }
            return {};
          }
          return cur->bash_executor.StartBashForScript(
              req, bash_args, bash_env, nested_budget, std::move(done));
        },
        std::move(token));
    co_return MapBashOutcomeForScript(std::move(bash_res));
  }

  // Execute tool body directly, bypassing top-level ExecutionObserver.
  const detail::ReadExecutionOptions nested_read_options{
      .supports_image_input = false,
  };
  ToolOutcome outcome = co_await RunToolBody(
      owner, validated, bash_env, nested_read_options, std::move(token));

  // MCP tools declaring `output_schema_json` resolve to parsed
  // `structured_json` even when `is_error` is true (ADR-0012).
  if (validated.spec == nullptr && has_output_schema) {
    if (std::optional<std::string> structured =
            std::move(outcome.structured_json);
        structured.has_value() && !pike::TrimAscii(*structured).empty()) {
      co_return codemode::NestedCallResult{
          .ok = true,
          .is_json = true,
          .value = std::move(*structured),
      };
    }
  }

  if (outcome.success) {
    co_return codemode::NestedCallResult{
        .ok = true,
        .is_json = false,
        .value = std::move(outcome.content),
    };
  }
  co_return codemode::NestedCallResult{
      .ok = false,
      .is_json = false,
      .value = FormatToolErrorForScript(outcome),
  };
}

codemode::NestedCallHost ToolPipeline::Impl::BuildCodemodeHost(
    std::string parent_call_id, BashSessionEnv bash_env) {
  const auto weak = lifetime.Weak();
  return codemode::NestedCallHost{
      .callable_tools = CollectCallableToolsForCodemode(),
      .max_concurrent_nested_calls =
          config.codemode.max_concurrent_nested_calls,
      .max_tool_calls = config.codemode.max_tool_calls,
      .is_read_only = [weak](std::string_view tool_name) -> bool {
        const Impl* cur = weak.Get();
        return cur == nullptr || cur->IsNestedToolReadOnly(tool_name);
      },
      .start_call =
          [weak, parent_call_id = std::move(parent_call_id),
           bash_env = std::move(bash_env)](
              std::uint64_t call_id, std::string tool_name,
              std::string arguments_json, pike::CancelToken cancel_token,
              codemode::NestedCallHost::NestedCompletionCallback on_complete)
          -> pike::AsyncOp {
        Impl* cur = weak.Get();
        if (cur == nullptr) {
          if (on_complete) {
            on_complete(codemode::NestedCallResult{
                .ok = false, .is_json = false, .value = "Operation aborted"});
          }
          return {};
        }
        ToolCallRequest nested_req{
            .id = parent_call_id + "::nested_" + std::to_string(call_id),
            .name = std::move(tool_name),
            .arguments = std::move(arguments_json),
        };
        return pike::StartTask(
            cur->loop,
            Impl::ExecuteNestedCallCoroutine(weak, std::move(nested_req),
                                             bash_env, std::move(cancel_token)),
            std::move(on_complete));
      },
      .handle_discover = [weak](const codemode::DiscoverRequest& req)
          -> codemode::DiscoverResult {
        const Impl* cur = weak.Get();
        if (cur == nullptr) {
          return {
              .ok = false,
              .is_json = false,
              .value = "Operation aborted",
          };
        }
        return cur->HandleCodemodeDiscover(req);
      },
  };
}

std::vector<ToolPipeline::Impl::ScheduleStep>
ToolPipeline::Impl::BuildBatchSchedule(
    std::span<const std::optional<detail::ValidatedCall>> validated) {
  std::vector<ScheduleStep> schedule;
  for (std::size_t i = 0; i < validated.size();) {
    const std::optional<detail::ValidatedCall>& current = validated[i];
    if (!current.has_value()) {
      ++i;
      continue;
    }
    if (IsReadOnlyCall(*current)) {
      const std::size_t begin = i;
      while (i < validated.size()) {
        const std::optional<detail::ValidatedCall>& next = validated[i];
        if (!next.has_value() || !IsReadOnlyCall(*next)) {
          break;
        }
        ++i;
      }
      schedule.push_back(ScheduleStep{
          .kind = ScheduleStepKind::kReadGroup, .begin = begin, .end = i});
    } else {
      schedule.push_back(ScheduleStep{
          .kind = ScheduleStepKind::kSerial, .begin = i, .end = i + 1});
      ++i;
    }
  }
  return schedule;
}

void ToolPipeline::Impl::ResolveWaveTargets(
    Impl* impl, const ScheduleStep& step,
    std::vector<std::optional<detail::ValidatedCall>>& validated,
    std::vector<ToolOutcome>& outcomes) {
  for (std::size_t i = step.begin; i < step.end; ++i) {
    std::optional<detail::ValidatedCall>& slot = validated[i];
    if (!slot.has_value()) {
      continue;
    }
    if (const pike::Status res = impl->ResolveCallTargets(*slot);
        !res.has_value()) {
      outcomes[i] = detail::FailOutcome(slot->request, res.error());
      slot.reset();
    }
  }
}

pike::Task<std::vector<ToolOutcome>> ToolPipeline::Impl::RunBatchCore(
    pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
    ToolBatchContext context, pike::CancelToken token) {
  std::vector<ToolOutcome> outcomes(calls.size());
  if (calls.empty()) {
    co_return outcomes;
  }
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcomes(calls);
  }
  if (const std::optional<pike::Error>& config_error = impl->config_error;
      config_error.has_value()) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      outcomes[i] = detail::FailOutcome(calls[i], *config_error);
    }
    co_return outcomes;
  }

  // Stage 1 (Validate). Stage 2 (Authorize) runs per scheduled wave below so
  // post-write/edit/patch atomic renames and shell mutations in earlier waves
  // are observed accurately.
  std::vector<std::optional<detail::ValidatedCall>> validated(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = impl->Validate(calls[i]);
    if (!checked.has_value()) {
      outcomes[i] = detail::FailOutcome(calls[i], std::move(checked.error()));
      continue;
    }
    validated[i] = std::move(*checked);
  }

  // Stage 3 (Schedule): maximal contiguous read-only waves (built-in or
  // `read_only` dynamic tools) run concurrently via `WhenAll`; mutating,
  // shell, and non-read-only dynamic tools keep strict serial order.
  const std::vector<ScheduleStep> schedule = BuildBatchSchedule(validated);

  // Copy session env and read options into the coroutine frame so they
  // stay valid across awaits.
  const BashSessionEnv bash_env = impl->ResolveBashSessionEnv(context);
  const detail::ReadExecutionOptions read_options{
      .supports_image_input = context.supports_image_input,
  };

  // Stage 4 (Execute) wave-by-wave on the single-threaded reactor.
  for (const ScheduleStep& step : schedule) {
    Impl* cur = owner.Get();
    if (cur == nullptr || token.IsCancelled()) {
      for (std::size_t i = step.begin; i < step.end; ++i) {
        if (const std::optional<detail::ValidatedCall>& slot = validated[i];
            slot.has_value()) {
          outcomes[i] = CancelledOutcome(slot->request);
        }
      }
      continue;
    }

    ResolveWaveTargets(cur, step, validated, outcomes);

    if (step.kind == ScheduleStepKind::kReadGroup) {
      std::vector<std::pair<std::size_t, const detail::ValidatedCall*>> wave;
      wave.reserve(step.end - step.begin);
      for (std::size_t i = step.begin; i < step.end; ++i) {
        if (const std::optional<detail::ValidatedCall>& slot = validated[i];
            slot.has_value()) {
          wave.emplace_back(i, &(*slot));
        }
      }
      if (wave.empty()) {
        continue;
      }
      if (wave.size() == 1) {
        outcomes[wave[0].first] = co_await ExecuteSingleCall(
            owner, *wave[0].second, bash_env, read_options, token);
        continue;
      }
      std::vector<pike::Task<ToolOutcome>> wave_tasks;
      wave_tasks.reserve(wave.size());
      for (const auto& [idx, call_ptr] : wave) {
        (void)idx;
        wave_tasks.push_back(
            ExecuteSingleCall(owner, *call_ptr, bash_env, read_options, token));
      }
      std::vector<ToolOutcome> wave_outcomes =
          co_await pike::WhenAll(std::move(wave_tasks));
      for (std::size_t k = 0; k < wave.size(); ++k) {
        outcomes[wave[k].first] = std::move(wave_outcomes[k]);
      }
      continue;
    }

    if (const std::optional<detail::ValidatedCall>& slot =
            validated[step.begin];
        slot.has_value()) {
      outcomes[step.begin] = co_await ExecuteSingleCall(owner, *slot, bash_env,
                                                        read_options, token);
    }
  }

  co_return outcomes;
}

pike::Task<std::vector<ToolOutcome>> ToolPipeline::Impl::ExecuteBatchCoroutine(
    pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
    ToolBatchContext context, pike::CancelToken external_token) {
  if (calls.empty()) {
    co_return std::vector<ToolOutcome>{};
  }
  Impl* impl = owner.Get();
  if (impl == nullptr || external_token.IsCancelled()) {
    co_return CancelledOutcomes(calls);
  }

  auto active = std::make_shared<ActiveBatch>();
  impl->active_batches.push_back(active);

  struct ActiveBatchGuard {
    ActiveBatchGuard(pike::WeakHandle<Impl> o, std::shared_ptr<ActiveBatch> b)
        : owner(std::move(o)), batch(std::move(b)) {}
    ActiveBatchGuard(const ActiveBatchGuard&) = delete;
    ActiveBatchGuard& operator=(const ActiveBatchGuard&) = delete;
    ActiveBatchGuard(ActiveBatchGuard&&) = delete;
    ActiveBatchGuard& operator=(ActiveBatchGuard&&) = delete;

    ~ActiveBatchGuard() {
      ext_reg.Reset();
      if (!completed && batch != nullptr && !batch->cancelled) {
        batch->cancelled = true;
        batch->cancel.Cancel();
      }
      if (Impl* cur = owner.Get(); cur != nullptr && batch != nullptr) {
        std::erase(cur->active_batches, batch);
      }
    }

    pike::WeakHandle<Impl> owner{};
    std::shared_ptr<ActiveBatch> batch{};
    pike::CancelToken::Registration ext_reg{};
    bool completed{false};
  };

  ActiveBatchGuard guard{owner, active};
  if (external_token.CanBeCancelled()) {
    guard.ext_reg = external_token.OnCancel([active]() {
      if (!active->cancelled) {
        active->cancelled = true;
        active->cancel.Cancel();
      }
    });
  }

  std::vector<ToolOutcome> outcomes = co_await RunBatchCore(
      owner, std::move(calls), std::move(context), active->cancel.Token());
  guard.completed = true;
  co_return outcomes;
}

// ---- ToolPipeline public facade ---------------------------------------------

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

ToolPipeline::~ToolPipeline() = default;

void ToolPipeline::SetExecutionObserver(ExecutionObserver observer) {
  impl_->config.observer = std::move(observer);
}

void ToolPipeline::SetOutputObserver(OutputObserver observer) {
  impl_->bash_executor.SetOutputObserver(std::move(observer));
}

void ToolPipeline::SetProgressObserver(ProgressObserver observer) {
  impl_->codemode_executor.SetProgressObserver(std::move(observer));
}

void ToolPipeline::SetToolsActivatedObserver(ToolsActivatedObserver observer) {
  impl_->config.tools_activated_observer = std::move(observer);
}

void ToolPipeline::SetBackgroundJobStartedObserver(
    BackgroundJobStartedObserver observer) {
  impl_->bash_executor.SetStartedObserver(std::move(observer));
}

void ToolPipeline::SetBackgroundJobCompletedObserver(
    BackgroundJobCompletedObserver observer) {
  impl_->bash_executor.SetCompletedObserver(std::move(observer));
}

bool ToolPipeline::HasActiveBackgroundJobs() const {
  return impl_->bash_executor.HasActiveJobs();
}

std::vector<BackgroundJobSnapshot> ToolPipeline::ActiveBackgroundJobs() const {
  return impl_->bash_executor.ActiveSnapshots();
}

pike::Task<pike::Result<BackgroundJobCompleted>>
ToolPipeline::StopBackgroundJob(std::string job_id) {
  return impl_->bash_executor.StopJob(std::move(job_id));
}

pike::Task<std::vector<BackgroundJobCompleted>>
ToolPipeline::StopAllBackgroundJobs() {
  return impl_->bash_executor.StopAllJobs();
}

std::vector<BackgroundJobSnapshot>
ToolPipeline::TerminateAllBackgroundJobsForTeardown(bool reset_ids) {
  return impl_->bash_executor.TerminateAllForTeardown(reset_ids);
}

void ToolPipeline::UpdateWorkspaceRoot(std::string workspace_root) {
  impl_->ApplyWorkspaceRoot(std::move(workspace_root));
}

const std::string& ToolPipeline::WorkspaceRoot() const noexcept {
  return impl_->config.workspace_root;
}

bool ToolPipeline::Cancel(pike::OpId batch_op) {
  if (batch_op == 0) {
    return false;
  }
  std::shared_ptr<Impl::ActiveBatch> target;
  for (const std::shared_ptr<Impl::ActiveBatch>& batch :
       impl_->active_batches) {
    if (batch->op == batch_op) {
      target = batch;
      break;
    }
  }
  if (target == nullptr) {
    return false;
  }
  if (!target->cancelled) {
    target->cancelled = true;
    target->cancel.Cancel();
  }
  return true;
}

std::size_t ToolPipeline::CancelActive() {
  std::size_t cancelled = 0;
  const auto weak = impl_->lifetime.Weak();
  if (!impl_->active_batches.empty()) {
    const std::vector<std::shared_ptr<Impl::ActiveBatch>> batches =
        impl_->active_batches;
    for (const std::shared_ptr<Impl::ActiveBatch>& batch : batches) {
      if (!batch->cancelled) {
        batch->cancelled = true;
        ++cancelled;
        batch->cancel.Cancel();
      }
    }
  }
  if (Impl* cur = weak.Get()) {
    cancelled += cur->procs.CancelAll();
  }
  return cancelled;
}

std::vector<pike::ai::ToolSchema> ToolPipeline::ToolSchemas() const {
  return impl_->ToolSchemas();
}

std::vector<std::string> ToolPipeline::ActiveToolNames() const {
  return impl_->active_tools;
}

std::vector<std::string> ToolPipeline::AllToolNames() const {
  const auto builtins = detail::BuiltinToolSpecs();
  std::vector<std::string> names;
  names.reserve(builtins.size() + impl_->dynamic_tools.size());
  for (const detail::ToolSpec& spec : builtins) {
    if (spec.requires_background_tasks &&
        !impl_->config.bash.background_tasks_enabled) {
      continue;
    }
    names.emplace_back(spec.name);
  }
  for (const std::unique_ptr<DynamicTool>& entry : impl_->dynamic_tools) {
    names.push_back(entry->schema.name);
  }
  return names;
}

void ToolPipeline::SetActiveTools(std::vector<std::string> names) {
  impl_->SetActiveTools(std::move(names));
}

std::vector<pike::ai::ToolSchema> ToolPipeline::ActivateTools(
    std::span<const std::string> names) {
  return impl_->ActivateTools(names);
}

void ToolPipeline::SyncPromotedTools(std::span<const std::string> names) {
  impl_->SyncPromotedTools(names);
}

void ToolPipeline::ConfigureToolSelection(const ToolSelectionOptions& options) {
  impl_->selection = options;
  impl_->RecomputeActiveTools();
}

void ToolPipeline::ApplyMcpAutoActivation(bool has_deferred_mcp) {
  impl_->ApplyMcpAutoActivation(has_deferred_mcp);
}

Status ToolPipeline::RegisterTool(DynamicTool tool) {
  if (tool.schema.name.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a non-empty tool name");
  }
  if (!tool.start) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a start callback for '" +
                    tool.schema.name + "'");
  }
  if (detail::FindTool(tool.schema.name, /*background_tasks_enabled=*/true) !=
      nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "dynamic tool '" + tool.schema.name +
                    "' conflicts with a built-in tool");
  }
  if (impl_->FindDynamic(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists, "dynamic tool '" + tool.schema.name +
                                               "' is already registered");
  }
  if (tool.schema.parameters_json.empty()) {
    tool.schema.parameters_json = R"({"type":"object"})";
  }
  PIKE_TRY(detail::ValidateDynamicParametersSchema(
      tool.schema.name, tool.schema.parameters_json));

  const std::string registered_name = tool.schema.name;
  const ToolExposure exposure = tool.exposure;
  impl_->dynamic_tools.push_back(
      std::make_unique<DynamicTool>(std::move(tool)));

  // Apply active-tool selection rules (direct default, `--tools` allowlist and
  // `+`/`-` deltas, `--exclude-tools`, `--no-tools`) for tools registered
  // after ConfigureToolSelection().
  if (exposure != ToolExposure::kHidden && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(registered_name)) {
    bool should_activate = (exposure == ToolExposure::kDirect);
    if (const auto& cli_tools = impl_->selection.cli_tools;
        cli_tools.has_value() && !cli_tools->empty()) {
      const auto& cli = *cli_tools;
      const bool all_modifiers = std::all_of(
          cli.begin(), cli.end(),
          [](const std::string& e) { return pike::config::IsToolModifier(e); });
      if (!all_modifiers) {
        const bool mentions_mcp = std::any_of(
            cli.begin(), cli.end(),
            [](const std::string& e) { return e.starts_with("mcp__"); });
        const bool matches_allowlist =
            std::any_of(cli.begin(), cli.end(), [&](const std::string& pat) {
              return !pike::config::IsToolModifier(pat) &&
                     detail::MatchesToolPattern(pat, registered_name);
            });
        if (matches_allowlist) {
          should_activate = true;
        } else if (mentions_mcp || !detail::IsMcpToolName(registered_name)) {
          should_activate = false;
        }
      }
      for (const std::string& entry_mod : cli) {
        if (!pike::config::IsToolModifier(entry_mod) || entry_mod.size() <= 1) {
          continue;
        }
        const std::string_view pat = std::string_view{entry_mod}.substr(1);
        if (detail::MatchesToolPattern(pat, registered_name)) {
          should_activate = (entry_mod[0] == '+');
        }
      }
    }
    if (should_activate && !impl_->IsActiveTool(registered_name)) {
      impl_->active_tools.push_back(registered_name);
    }
  }
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  for (auto it = impl_->dynamic_tools.begin(); it != impl_->dynamic_tools.end();
       ++it) {
    if ((*it)->schema.name == name) {
      impl_->dynamic_tools.erase(it);
      impl_->active_tools.erase(std::remove(impl_->active_tools.begin(),
                                            impl_->active_tools.end(), name),
                                impl_->active_tools.end());
      impl_->promoted_tools.erase(std::string{name});
      return true;
    }
  }
  return false;
}

bool ToolPipeline::UpdateToolExposure(std::string_view name,
                                      ToolExposure exposure) {
  DynamicTool* entry = impl_->FindDynamicMutable(name);
  if (entry == nullptr) {
    return false;
  }
  entry->exposure = exposure;
  if (exposure == ToolExposure::kDirect && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(name)) {
    if (!impl_->IsActiveTool(name)) {
      impl_->active_tools.emplace_back(name);
    }
  } else {
    impl_->active_tools.erase(std::remove(impl_->active_tools.begin(),
                                          impl_->active_tools.end(), name),
                              impl_->active_tools.end());
  }
  return true;
}

bool ToolPipeline::HasTool(std::string_view name) const {
  return impl_->FindBuiltin(name) != nullptr ||
         impl_->FindDynamic(name) != nullptr;
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    BatchCallback on_complete) {
  return StartBatch(calls, ToolBatchContext{}, std::move(on_complete));
}

pike::Task<std::vector<ToolOutcome>> ToolPipeline::ExecuteBatch(
    std::span<const ToolCallRequest> calls, ToolBatchContext context,
    pike::CancelToken token) {
  return Impl::ExecuteBatchCoroutine(
      impl_->lifetime.Weak(),
      std::vector<ToolCallRequest>(calls.begin(), calls.end()),
      std::move(context), std::move(token));
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    ToolBatchContext context,
                                    BatchCallback on_complete) {
  auto active = std::make_shared<Impl::ActiveBatch>();
  std::vector<ToolCallRequest> owned_calls(calls.begin(), calls.end());
  const auto weak = impl_->lifetime.Weak();
  impl_->active_batches.push_back(active);

  pike::AsyncOp started = pike::StartTask(
      impl_->loop,
      Impl::RunBatchCore(weak, std::move(owned_calls), std::move(context),
                         active->cancel.Token()),
      [weak, active,
       cb = std::move(on_complete)](std::vector<ToolOutcome> outcomes) mutable {
        Impl* cur = weak.Get();
        if (cur == nullptr) {
          return;
        }
        std::erase(cur->active_batches, active);
        if (cb) {
          cb(std::move(outcomes));
        }
      });

  const pike::OpId op = started.op;
  Impl* cur = weak.Get();
  if (cur == nullptr) {
    started.Cancel();
    return op;
  }
  if (started.cancel) {
    active->op = op;
    active->task_op = std::move(started);
  } else {
    std::erase(cur->active_batches, active);
  }
  return op;
}

std::vector<std::string> ResolveDefaultTools(
    const std::vector<std::string>& entries, bool background_tasks_enabled) {
  auto trim_ascii = [](std::string_view sv) noexcept -> std::string_view {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                           sv.front() == '\r' || sv.front() == '\n')) {
      sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                           sv.back() == '\r' || sv.back() == '\n')) {
      sv.remove_suffix(1);
    }
    return sv;
  };

  std::vector<std::string> explicit_base;
  bool has_explicit = false;
  bool has_modifier = false;
  for (const std::string& raw : entries) {
    const std::string_view trimmed = trim_ascii(raw);
    if (trimmed.empty()) {
      continue;
    }
    if (pike::config::IsToolModifier(trimmed)) {
      has_modifier = true;
    } else {
      has_explicit = true;
      if (std::find(explicit_base.begin(), explicit_base.end(), trimmed) ==
          explicit_base.end()) {
        explicit_base.emplace_back(trimmed);
      }
    }
  }

  if (!has_explicit) {
    if (!has_modifier) {
      return {};
    }
    std::vector<std::string> base;
    const auto defaults =
        detail::DefaultActiveToolNames(background_tasks_enabled);
    base.reserve(defaults.size());
    for (const std::string_view name : defaults) {
      base.emplace_back(name);
    }
    return pike::config::ApplyToolModifiers(base, entries);
  }
  return pike::config::ApplyToolModifiers(explicit_base, entries);
}

std::string_view BuiltinToolPromptSnippet(std::string_view name) noexcept {
  const detail::ToolSpec* spec =
      detail::FindTool(name, /*background_tasks_enabled=*/true);
  return spec != nullptr ? spec->prompt_snippet : std::string_view{};
}

}  // namespace pike::tools
