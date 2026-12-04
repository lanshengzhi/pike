#include "BashRender.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {

namespace {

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

template <typename StartFn>
auto AwaitRawBash(StartFn&& start_fn, pike::CancelToken token) {
  return detail::AwaitAsyncOp<pike::Result<bash_kernel::BashOutcome>>(
      std::forward<StartFn>(start_fn),
      []() -> pike::Result<bash_kernel::BashOutcome> {
        return bash_kernel::BashOutcome{
            .stop = bash_kernel::Aborted{.still_stopping = false}};
      },
      std::move(token), detail::AsyncCancelMode::kGracefulSettle);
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
    pike::json::Writer w;
    w.BeginObject();
    w.Field("output", wire.output);
    w.Field("exit_code", wire.exit_code);
    w.Field("execution_stop", wire.execution_stop);
    w.Field("truncated", wire.truncated);
    w.OptField("spill_path", wire.spill_path);
    w.Field("wall_time_ms", wire.wall_time_ms);
    w.EndObject();
    std::string json = w.Finish();
    if (json.empty()) {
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

pike::Status ToolPipeline::Impl::CheckNestedVisibility(
    std::string_view name) const {
  if (selection.no_tools) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + std::string{name} + "' is disabled by tool selection");
  }
  if (IsExcludedBySelection(name)) {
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
    if (IsExcludedByCliTools(spec->name,
                             /*enforce_positive_allowlist=*/false)) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + std::string{name} + "' is excluded by tool selection");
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
    if (IsExcludedByCliTools(dyn->schema.name,
                             /*enforce_positive_allowlist=*/dyn->exposure ==
                                 ToolExposure::kDeferred)) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + std::string{name} + "' is excluded by tool selection");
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
      entry.description = detail::FirstLine(spec->description);
      entry.exposure = "direct";
      entry.read_only = spec->read_only;
    } else if (const DynamicTool* dyn = FindDynamic(name)) {
      entry.namespace_name = ResolveDynamicToolNamespace(*dyn);
      entry.description = detail::FirstLine(dyn->schema.description);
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

  pike::json::Writer w;
  w.BeginArray();
  for (const codemode::SearchToolHitWire& hit : hits) {
    w.BeginObject();
    w.Field("name", hit.name);
    w.Field("js_name", hit.js_name);
    w.Field("namespace", hit.namespace_name);
    w.Field("description", hit.description);
    w.Field("exposure", hit.exposure);
    w.Field("read_only", hit.read_only);
    w.Field("score", hit.score);
    w.EndObject();
  }
  w.EndArray();
  std::string json = w.Finish();
  if (json.empty()) {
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

}  // namespace pike::tools
