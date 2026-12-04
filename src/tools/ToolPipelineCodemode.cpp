#include "BashRender.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/JsonCodec.hpp"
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

std::string_view ResolveDynamicToolNamespace(const DynamicTool& dyn) noexcept {
  if (dyn.tool_namespace.has_value() && !dyn.tool_namespace->name.empty()) {
    return dyn.tool_namespace->name;
  }
  const std::string_view name = dyn.schema.name;
  if (name.starts_with("mcp__")) {
    const std::string_view rest = name.substr(5U);
    const std::size_t sep = rest.find("__");
    if (sep != std::string_view::npos && sep > 0U) {
      return rest.substr(0U, sep);
    }
  }
  return detail::IsMcpToolName(name) ? std::string_view{"mcp"}
                                     : std::string_view{"dynamic"};
}

bool ToolMatchesNamespace(const codemode::ToolMetadataView& tool,
                          std::string_view filter) noexcept {
  if (EqualsAsciiIgnoreCase(tool.namespace_name, filter)) {
    return true;
  }
  return std::ranges::any_of(tool.namespace_aliases, [&](std::string_view a) {
    return EqualsAsciiIgnoreCase(a, filter);
  });
}

template <typename StartFn>
auto AwaitRawBash(StartFn&& start_fn, pike::CancelToken token) {
  return pike::AwaitAsyncOp<pike::Result<bash_kernel::BashOutcome>>(
      std::forward<StartFn>(start_fn),
      []() -> pike::Result<bash_kernel::BashOutcome> {
        return bash_kernel::BashOutcome{
            .stop = bash_kernel::Aborted{.still_stopping = false}};
      },
      std::move(token), pike::AsyncCancelMode::kGracefulSettle);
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
    return {.ok = false, .is_json = false, .value = res.error().message};
  }
  const bash_kernel::BashOutcome& outcome = *res;
  auto serialize_resolved = [&](int exit_code, std::string_view stop_name) {
    const codemode::NestedBashResultWire wire{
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
    std::string json = pike::json::ToJsonString(wire);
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
              .value = s.detail.empty()
                           ? std::string{"bash: failed to spawn subprocess"}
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

std::optional<codemode::ToolMetadataView>
ToolPipeline::Impl::ResolveCodemodeToolView(std::string_view raw_name) const {
  if (const detail::ToolSpec* spec = FindBuiltin(raw_name)) {
    const bool is_bash = spec->kind == detail::ToolKind::kBash;
    return codemode::ToolMetadataView{
        .raw_name = spec->name,
        .namespace_name = "builtin",
        .description = spec->description,
        .input_schema_json = is_bash ? detail::BashParametersSchema(
                                           /*background_tasks_enabled=*/false)
                                     : ParametersSchemaFor(*spec),
        .output_schema_json = std::nullopt,
        .return_type_override =
            is_bash ? std::optional<
                          std::string_view>{codemode::kNestedBashReturnType}
                    : std::optional<std::string_view>{"string"},
        .exposure = spec->exposure,
        .read_only = spec->read_only,
        .is_builtin = true,
    };
  }
  if (const DynamicTool* dyn = FindDynamic(raw_name)) {
    codemode::ToolMetadataView view{
        .raw_name = dyn->schema.name,
        .namespace_name = ResolveDynamicToolNamespace(*dyn),
        .description = dyn->schema.description,
        .input_schema_json = dyn->schema.parameters_json,
        .output_schema_json =
            dyn->output_schema_json.has_value()
                ? std::optional<std::string_view>{*dyn->output_schema_json}
                : std::nullopt,
        .return_type_override = std::nullopt,
        .exposure = dyn->exposure,
        .read_only = dyn->read_only,
        .is_builtin = false,
    };
    if (dyn->tool_namespace.has_value()) {
      view.namespace_description = dyn->tool_namespace->description;
      view.namespace_instructions = dyn->tool_namespace->instructions;
      view.namespace_aliases = dyn->tool_namespace->aliases;
    }
    return view;
  }
  return std::nullopt;
}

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
  const auto view = ResolveCodemodeToolView(name);
  if (!view.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "unknown tool '" + std::string{name} + "'");
  }
  if (view->exposure == ToolExposure::kModelOnly) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool '" + std::string{name} +
                          "' is model-only and cannot be called from codemode");
  }
  if (view->exposure == ToolExposure::kHidden) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool '" + std::string{name} + "' is hidden");
  }
  if (view->is_builtin && selection.no_builtin_tools &&
      detail::IsCoreBuiltinToolName(view->raw_name,
                                    config.bash.background_tasks_enabled)) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + std::string{name} + "' is disabled by tool selection");
  }
  if (IsExcludedByCliTools(view->raw_name,
                           /*enforce_positive_allowlist=*/!view->is_builtin &&
                               view->IsDeferred())) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + std::string{name} + "' is excluded by tool selection");
  }
  if (view->exposure == ToolExposure::kDirect &&
      !IsActiveTool(view->raw_name)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool '" + std::string{name} + "' is not active");
  }
  return pike::Ok();
}

bool ToolPipeline::Impl::IsNestedToolReadOnly(std::string_view name) const {
  const auto view = ResolveCodemodeToolView(name);
  // Unknown tools fail immediately during validation without mutating state.
  return !view.has_value() || view->read_only;
}

std::vector<codemode::ToolMetadataView>
ToolPipeline::Impl::CollectCallableToolViews() const {
  std::vector<codemode::ToolMetadataView> views;
  std::unordered_set<std::string_view> seen;
  auto try_add = [&](std::string_view name) {
    if (seen.contains(name) || !CheckNestedVisibility(name).has_value()) {
      return;
    }
    if (const auto view = ResolveCodemodeToolView(name); view.has_value()) {
      seen.insert(view->raw_name);
      views.push_back(*view);
    }
  };
  for (const std::string& name : active_tools) {
    try_add(name);
  }
  for (const std::unique_ptr<DynamicTool>& dyn : dynamic_tools) {
    if (dyn->exposure == ToolExposure::kDeferred) {
      try_add(dyn->schema.name);
    }
  }
  return views;
}

std::vector<codemode::CallableToolEntryWire>
ToolPipeline::Impl::CollectCallableToolsForCodemode() const {
  const std::vector<codemode::ToolMetadataView> views =
      CollectCallableToolViews();
  std::vector<codemode::CallableToolEntryWire> entries;
  entries.reserve(views.size());
  for (const codemode::ToolMetadataView& view : views) {
    entries.push_back(codemode::CallableToolEntryWire{
        .raw_name = std::string{view.raw_name},
        .js_name = codemode::NormalizeCodemodeIdentifier(view.raw_name),
        .namespace_name = std::string{view.namespace_name},
        .description = detail::FirstLine(view.description),
        .exposure = view.IsDeferred() ? "deferred" : "direct",
        .read_only = view.read_only,
    });
  }
  return entries;
}

std::string ToolPipeline::Impl::BuildCodemodeToolDescription() const {
  std::vector<codemode::ToolMetadataView> direct_tools;
  for (const std::string& name : active_tools) {
    // Strictly never inline `kDeferred` tools (even if promoted into
    // `active_tools` by `tool_search`) so `codemode`'s frozen schema stays
    // byte-identical across turns (ADR-0012).
    if (!CheckNestedVisibility(name).has_value()) {
      continue;
    }
    if (const auto view = ResolveCodemodeToolView(name);
        view.has_value() && !view->IsDeferred()) {
      direct_tools.push_back(*view);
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

  const std::vector<codemode::ToolMetadataView> callable =
      CollectCallableToolViews();
  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string_view, const codemode::ToolMetadataView*>
      by_name;
  docs.reserve(callable.size());
  by_name.reserve(callable.size());

  for (const codemode::ToolMetadataView& view : callable) {
    if (!ns_filter.empty() && !ToolMatchesNamespace(view, ns_filter)) {
      continue;
    }
    docs.push_back(detail::CreateToolSearchDocument(
        view.raw_name, view.description, view.input_schema_json,
        view.namespace_name, view.namespace_description,
        view.namespace_instructions));
    by_name.emplace(view.raw_name, &view);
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
    const codemode::ToolMetadataView& view = *it->second;
    hits.push_back(codemode::SearchToolHitWire{
        .name = std::string{view.raw_name},
        .js_name = codemode::NormalizeCodemodeIdentifier(view.raw_name),
        .namespace_name = std::string{view.namespace_name},
        .description = detail::FirstLine(view.description),
        .exposure = view.IsDeferred() ? "deferred" : "direct",
        .read_only = view.read_only,
        .score = m.score,
    });
  }

  std::string json = pike::json::ToJsonString(hits);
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
  const std::vector<codemode::ToolMetadataView> callable =
      CollectCallableToolViews();
  const codemode::ToolMetadataView* matched = nullptr;
  for (const codemode::ToolMetadataView& view : callable) {
    if (view.raw_name == requested) {
      matched = &view;
      break;
    }
  }
  if (matched == nullptr) {
    for (const codemode::ToolMetadataView& view : callable) {
      if (codemode::NormalizeCodemodeIdentifier(view.raw_name) == requested) {
        matched = &view;
        break;
      }
    }
  }
  if (matched == nullptr) {
    return {
        .ok = false,
        .is_json = false,
        .value = "Tool '" + req.name + "' is not available in codemode",
    };
  }
  return {
      .ok = true,
      .is_json = false,
      .value = codemode::RenderToolDescription(*matched),
  };
}

codemode::DiscoverResult ToolPipeline::Impl::HandleCodemodeDescribeNamespace(
    const codemode::DiscoverRequest& req) const {
  const std::string_view requested = pike::TrimAscii(req.name);
  const std::vector<codemode::ToolMetadataView> callable =
      CollectCallableToolViews();
  std::vector<codemode::ToolMetadataView> matched_tools;
  codemode::NamespaceDeclarationInfo ns_info{};
  std::vector<std::string_view> available_namespaces;
  std::unordered_set<std::string_view> seen_namespaces;

  for (const codemode::ToolMetadataView& view : callable) {
    if (!view.namespace_name.empty() &&
        seen_namespaces.insert(view.namespace_name).second) {
      available_namespaces.push_back(view.namespace_name);
    }
    if (!ToolMatchesNamespace(view, requested)) {
      continue;
    }
    if (ns_info.name.empty()) {
      ns_info = {
          .name = view.namespace_name,
          .description = view.is_builtin
                             ? std::string_view{"Built-in Pike workspace tools"}
                             : view.namespace_description,
          .instructions = view.namespace_instructions,
      };
    }
    matched_tools.push_back(view);
  }

  if (matched_tools.empty()) {
    std::string msg = "Unknown or empty namespace '" + req.name + "'.";
    if (!available_namespaces.empty()) {
      msg += " Available namespaces: ";
      for (std::size_t i = 0U; i < available_namespaces.size(); ++i) {
        if (i > 0U) {
          msg += ", ";
        }
        msg.append(available_namespaces[i]);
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
