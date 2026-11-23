#include "pike/tools/ToolPipeline.hpp"

#include "BashOutput.hpp"
#include "BuiltinFileTools.hpp"
#include "BuiltinSearchTools.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "CodemodeSandbox.hpp"

#include <limits.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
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

}  // namespace

// ---- Non-blocking batch execution (ADR-0012) ----

struct ToolPipeline::Impl::BatchState
    : std::enable_shared_from_this<BatchState> {
  Impl* impl{nullptr};
  std::shared_ptr<bool> alive{};
  pike::OpId op{0};
  ToolBatchContext context{};
  std::vector<std::optional<detail::ValidatedCall>> validated{};
  std::vector<ScheduleStep> schedule{};
  std::vector<ToolOutcome> outcomes{};
  std::size_t step_index{0};
  BatchCallback on_complete{};
  std::move_only_function<void()> active_cancel{};
  bool cancelled{false};
  bool done{false};
  bool advancing{false};
  bool codemode_running{false};

  void Finish() {
    if (done) {
      return;
    }
    done = true;
    active_cancel = {};
    if (*alive) {
      impl->active_batches.erase(op);
    }
    BatchCallback cb = std::move(on_complete);
    std::vector<ToolOutcome> final_outcomes = std::move(outcomes);
    if (cb) {
      cb(std::move(final_outcomes));
    }
    if (*alive) {
      impl->loop.Complete(op);
    }
  }

  void Cancel() {
    if (done || cancelled) {
      return;
    }
    cancelled = true;
    auto cancel_fn = std::move(active_cancel);
    active_cancel = {};
    if (cancel_fn) {
      cancel_fn();
    }
    if (!done && !advancing && !codemode_running) {
      Advance();
    }
  }

  bool StartReadGroupStep(const ScheduleStep& step) {
    std::vector<std::size_t> group;
    group.reserve(step.end - step.begin);
    for (std::size_t i = step.begin; i < step.end; ++i) {
      group.push_back(i);
    }
    auto self = shared_from_this();
    bool sync_done = false;
    active_cancel =
        detail::StartReadGroup(impl->loop, impl->procs, impl->config, validated,
                               group, outcomes, [self, &sync_done]() {
                                 self->active_cancel = {};
                                 if (self->advancing) {
                                   sync_done = true;
                                   return;
                                 }
                                 self->Advance();
                               });
    if (cancelled && active_cancel) {
      auto cancel_fn = std::move(active_cancel);
      active_cancel = {};
      cancel_fn();
      return true;
    }
    return sync_done;
  }

  template <typename StartFn>
  bool StartAsyncStep(std::size_t idx, StartFn&& start_fn) {
    auto self = shared_from_this();
    auto step_done = std::make_shared<bool>(false);
    bool sync_done = false;
    pike::AsyncOp async_op = std::forward<StartFn>(start_fn)(
        [self, idx, step_done, &sync_done](ToolOutcome outcome) {
          if (*step_done) {
            return;
          }
          *step_done = true;
          self->active_cancel = {};
          self->outcomes[idx] = std::move(outcome);
          if (self->cancelled) {
            return;
          }
          if (self->advancing) {
            sync_done = true;
            return;
          }
          self->Advance();
        });
    if (sync_done || *step_done) {
      return true;
    }
    active_cancel = [op = std::move(async_op)]() mutable { op.Cancel(); };
    return false;
  }

  void StartCodemodeStep(std::size_t idx) {
    auto self = shared_from_this();
    auto timer_fired = std::make_shared<bool>(false);
    const pike::OpId timer = impl->loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0}, [self, idx, timer_fired]() {
          if (!*self->alive || self->done) {
            return;
          }
          *timer_fired = true;
          const detail::ValidatedCall& c = *self->validated[idx];
          if (self->cancelled) {
            self->outcomes[idx] = detail::FailOutcome(
                c.request, pike::MakeError(pike::ErrorCode::kCancelled,
                                           "Operation aborted"));
            self->Advance();
            return;
          }
          self->impl->Notify(c.request, ToolPipeline::ExecutionPhase::kStarted);
          self->active_cancel = [self]() {
            if (*self->alive) {
              (void)self->impl->sandbox->CancelActive();
            }
          };
          self->codemode_running = true;
          self->outcomes[idx] = self->impl->ExecuteCodemode(
              c.request, std::get<detail::CodemodeArgs>(c.args), self->context);
          self->codemode_running = false;
          self->active_cancel = {};
          if (*self->alive) {
            self->impl->Notify(c.request,
                               ToolPipeline::ExecutionPhase::kFinished);
          }
          self->Advance();
        });
    active_cancel = [self, idx, timer, timer_fired]() {
      if (!*timer_fired && *self->alive) {
        (void)self->impl->loop.CancelTimer(timer);
        const detail::ValidatedCall& c = *self->validated[idx];
        self->outcomes[idx] = detail::FailOutcome(
            c.request,
            pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
      }
    };
  }

  void Advance() {
    if (done || advancing) {
      return;
    }
    advancing = true;
    struct ResetAdvancing {
      explicit ResetAdvancing(bool& f) : flag(f) {}
      ~ResetAdvancing() { flag = false; }
      ResetAdvancing(const ResetAdvancing&) = delete;
      ResetAdvancing& operator=(const ResetAdvancing&) = delete;
      ResetAdvancing(ResetAdvancing&&) = delete;
      ResetAdvancing& operator=(ResetAdvancing&&) = delete;
      bool& flag;
    } reset{advancing};

    while (!done && step_index < schedule.size()) {
      const ScheduleStep step = schedule[step_index++];

      if (cancelled) {
        for (std::size_t i = step.begin; i < step.end; ++i) {
          if (const std::optional<detail::ValidatedCall>& call = validated[i];
              call.has_value()) {
            outcomes[i] = detail::FailOutcome(
                call->request, pike::MakeError(pike::ErrorCode::kCancelled,
                                               "Operation aborted"));
          }
        }
        continue;
      }

      if (step.kind == ScheduleStepKind::kReadGroup) {
        if (!StartReadGroupStep(step)) {
          return;
        }
        continue;
      }

      const std::size_t idx = step.begin;
      const std::optional<detail::ValidatedCall>& slot = validated[idx];
      if (!slot.has_value()) {
        continue;
      }
      const detail::ValidatedCall& call = *slot;

      if (call.spec == nullptr) {
        if (!StartAsyncStep(idx, [&](Impl::SingleToolCallback done_cb) {
              return impl->StartDynamicCall(call, std::move(done_cb));
            })) {
          return;
        }
        continue;
      }
      if (call.spec->kind == detail::ToolKind::kBash) {
        if (!StartAsyncStep(idx, [&](Impl::SingleToolCallback done_cb) {
              return impl->StartBashCall(call,
                                         impl->ResolveBashSessionEnv(context),
                                         std::move(done_cb));
            })) {
          return;
        }
        continue;
      }
      if (call.spec->kind == detail::ToolKind::kCodemode) {
        StartCodemodeStep(idx);
        return;
      }

      impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
      outcomes[idx] = impl->ExecuteLocalSync(call);
      impl->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    }

    Finish();
  }
};

// ---- ToolPipeline::Impl core ------------------------------------------------

ToolPipeline::Impl::Impl(pike::EventLoop& loop_ref, Config cfg)
    : loop(loop_ref),
      config(std::move(cfg)),
      procs(loop_ref),
      selection(config.selection) {
  if (config.workspace_root.empty()) {
    config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "tool pipeline requires a workspace_root");
  } else {
    char resolved[PATH_MAX];
    if (::realpath(config.workspace_root.c_str(), resolved) == nullptr) {
      config_error = pike::MakeError(
          pike::ErrorCode::kInvalidArgument,
          "workspace_root '" + config.workspace_root +
              "' is not an existing directory: " + std::strerror(errno));
    } else {
      config.workspace_root = resolved;
    }
  }

  if (!config.initial_active_tools.empty()) {
    SetActiveTools(config.initial_active_tools);
  } else {
    RecomputeActiveTools();
  }

  CodemodeSandboxConfig sandbox_config;
  sandbox_config.memory_limit_bytes = config.codemode_memory_limit_bytes;
  sandbox_config.wall_clock_timeout = config.codemode_default_timeout;
  sandbox_config.host_invoker = [this](const CodemodeHostCall& call,
                                       CodemodeHostCallback complete) {
    return StartHostCall(call, config.bash_session_env, std::move(complete));
  };
  sandbox = std::make_unique<CodemodeSandbox>(loop, std::move(sandbox_config));
}

ToolPipeline::Impl::~Impl() {
  *alive = false;
  (void)CancelAllHostJobs();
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

bool ToolPipeline::Impl::HasRegisteredTool(std::string_view name) const {
  return detail::FindTool(name) != nullptr || FindDynamic(name) != nullptr;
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
    if (detail::FindTool(name) != nullptr ||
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
    if (const detail::ToolSpec* spec = detail::FindTool(name)) {
      active_tools.push_back(name);
      existing.insert(name);
      added.push_back(pike::ai::ToolSchema{
          .name = std::string{spec->name},
          .description = std::string{spec->description},
          .parameters_json = std::string{spec->parameters_schema},
      });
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
  // entry starts with `mcp__` (matching pi's --tools help contract).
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
    if (selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(spec.name)) {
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

  // 1. Base built-in defaults (`read`, `bash`, `edit`, `write`) or
  // `settings.json` `defaultTools`.
  std::vector<std::string> base;
  if (!selection.no_builtin_tools) {
    if (selection.settings_default_tools.has_value()) {
      base =
          pike::config::ResolveDefaultTools(*selection.settings_default_tools);
    } else {
      for (const std::string_view name : detail::DefaultActiveToolNames()) {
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

void ToolPipeline::Impl::ApplyMcpAutoActivation(bool has_codemode_mcp,
                                                bool has_deferred_mcp,
                                                bool auto_enable_codemode) {
  if (selection.no_tools) {
    return;
  }
  std::vector<std::string> to_activate;
  if (has_codemode_mcp && auto_enable_codemode &&
      !IsExcludedBySelection("codemode")) {
    to_activate.push_back("codemode");
  }
  if (has_deferred_mcp && !IsExcludedBySelection("tool_search")) {
    to_activate.push_back("tool_search");
  }
  if (!to_activate.empty()) {
    (void)ActivateTools(to_activate);
  }
}

bool ToolPipeline::Impl::IsActiveTool(std::string_view name) const {
  return std::any_of(active_tools.begin(), active_tools.end(),
                     [name](const std::string& n) { return n == name; });
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ToolSchemas() const {
  const bool codemode_active = IsActiveTool("codemode");
  const bool mode_only = codemode_active && selection.codemode_mode == "only";
  std::vector<CodemodeToolDescriptor> callable;
  if (codemode_active) {
    callable = BuildCodemodeCallableTools();
  }

  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(active_tools.size());
  for (const std::string& name : active_tools) {
    if (const detail::ToolSpec* spec = detail::FindTool(name)) {
      if (spec->kind == detail::ToolKind::kCodemode) {
        schemas.push_back(pike::ai::ToolSchema{
            .name = std::string{spec->name},
            .description = BuildCodemodeDescription(callable, mode_only),
            .parameters_json = std::string{spec->parameters_schema},
        });
        continue;
      }
      if (mode_only && spec->exposure == ToolExposure::kDirect) {
        continue;  // Hidden from top-level declarations in `only` mode.
      }
      std::string description{spec->description};
      if (codemode_active && spec->exposure == ToolExposure::kDirect) {
        description +=
            "\n\nCodemode: `tools." + detail::ToCodemodeIdentifier(spec->name) +
            "(args)` resolves to " + std::string{spec->output_summary} + ".";
      }
      schemas.push_back(pike::ai::ToolSchema{
          .name = std::string{spec->name},
          .description = std::move(description),
          .parameters_json = std::string{spec->parameters_schema},
      });
    } else if (const DynamicTool* dyn = FindDynamic(name)) {
      if (dyn->exposure == ToolExposure::kHidden) {
        continue;
      }
      if (mode_only && dyn->exposure == ToolExposure::kDirect) {
        continue;
      }
      pike::ai::ToolSchema schema = dyn->schema;
      if (codemode_active && dyn->exposure == ToolExposure::kDirect) {
        schema.description +=
            "\n\nCodemode: `tools." +
            detail::ToCodemodeIdentifier(schema.name) + "(args)` resolves to " +
            (dyn->output_schema_json.has_value() ? std::string{"an object"}
                                                 : std::string{"a string"}) +
            ".";
      }
      schemas.push_back(std::move(schema));
    }
  }
  return schemas;
}

// ---- Stage 1: Validate ----

pike::Result<detail::ValidatedCall> ToolPipeline::Impl::Validate(
    const ToolCallRequest& call, bool from_codemode) const {
  const detail::ToolSpec* spec = detail::FindTool(call.name);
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
  if (from_codemode && spec->exposure == ToolExposure::kModelOnly) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: host tools cannot invoke '" + call.name + "'");
  }
  PIKE_ASSIGN_OR_RETURN(detail::ValidatedArgs args,
                        detail::ValidateBuiltinArguments(spec->kind, call));
  return detail::ValidatedCall{
      .request = call, .spec = spec, .args = std::move(args)};
}

// ---- Stage 2: Authorize ----
// Unconfined path resolution against cwd + `~` expansion; regular-file &
// inode-identity checks for read/write/edit.

pike::Status ToolPipeline::Impl::AuthorizeCall(
    detail::ValidatedCall& call) const {
  if (call.spec == nullptr) {
    return pike::Ok();
  }
  switch (call.spec->kind) {
    case detail::ToolKind::kRead:
    case detail::ToolKind::kWrite:
    case detail::ToolKind::kEdit: {
      const std::string& raw_path =
          call.spec->kind == detail::ToolKind::kRead
              ? std::get<detail::ReadArgs>(call.args).path
              : (call.spec->kind == detail::ToolKind::kWrite
                     ? std::get<detail::WriteArgs>(call.args).path
                     : std::get<detail::EditArgs>(call.args).path);
      PIKE_ASSIGN_OR_RETURN(
          call.resolved_path,
          detail::ResolveToolPath(raw_path, config.workspace_root));
      PIKE_ASSIGN_OR_RETURN(
          call.authorized_identity,
          detail::AuthorizeFileTarget(call.resolved_path, raw_path));
      return pike::Ok();
    }
    case detail::ToolKind::kGrep: {
      const auto& g = std::get<detail::GrepParams>(call.args);
      const std::string_view p = (g.path.has_value() && !g.path->empty())
                                     ? std::string_view{*g.path}
                                     : std::string_view{"."};
      PIKE_ASSIGN_OR_RETURN(call.resolved_path,
                            detail::ResolveToolPath(p, config.workspace_root));
      return pike::Ok();
    }
    case detail::ToolKind::kFind: {
      const auto& f = std::get<detail::FindParams>(call.args);
      const std::string_view p = (f.path.has_value() && !f.path->empty())
                                     ? std::string_view{*f.path}
                                     : std::string_view{"."};
      PIKE_ASSIGN_OR_RETURN(call.resolved_path,
                            detail::ResolveToolPath(p, config.workspace_root));
      return pike::Ok();
    }
    case detail::ToolKind::kLs: {
      const auto& l = std::get<detail::LsParams>(call.args);
      const std::string_view p = (l.path.has_value() && !l.path->empty())
                                     ? std::string_view{*l.path}
                                     : std::string_view{"."};
      PIKE_ASSIGN_OR_RETURN(call.resolved_path,
                            detail::ResolveToolPath(p, config.workspace_root));
      return pike::Ok();
    }
    case detail::ToolKind::kBash:
    case detail::ToolKind::kCodemode:
    case detail::ToolKind::kToolSearch:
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
    if ((entry->exposure != ToolExposure::kCodemode &&
         entry->exposure != ToolExposure::kDeferred) ||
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

ToolOutcome ToolPipeline::Impl::ExecuteLocalSync(
    const detail::ValidatedCall& call) {
  if (call.spec == nullptr) {
    return detail::FailOutcome(
        call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                      "dynamic tool is not synchronous"));
  }
  switch (call.spec->kind) {
    case detail::ToolKind::kRead:
      return detail::ExecuteRead(
          call.request, std::get<detail::ReadArgs>(call.args),
          call.resolved_path, config.max_read_bytes, call.authorized_identity);
    case detail::ToolKind::kWrite:
      return detail::ExecuteWrite(call.request,
                                  std::get<detail::WriteArgs>(call.args),
                                  call.resolved_path, call.authorized_identity);
    case detail::ToolKind::kEdit:
      return detail::ExecuteEdit(
          call.request, std::get<detail::EditArgs>(call.args),
          call.resolved_path, config.max_read_bytes, call.authorized_identity);
    case detail::ToolKind::kLs: {
      auto res = detail::ExecuteLs(call.resolved_path,
                                   std::get<detail::LsParams>(call.args).limit);
      return res.has_value()
                 ? detail::OkOutcome(call.request, std::move(*res))
                 : detail::FailOutcome(call.request, std::move(res.error()));
    }
    case detail::ToolKind::kToolSearch:
      return ExecuteToolSearch(call.request,
                               std::get<detail::ToolSearchArgs>(call.args));
    case detail::ToolKind::kBash:
    case detail::ToolKind::kGrep:
    case detail::ToolKind::kFind:
    case detail::ToolKind::kCodemode:
      return detail::FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kInternal,
                          "non-local tool dispatched synchronously"));
  }
  return detail::FailOutcome(
      call.request,
      pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"));
}

void ToolPipeline::Impl::Notify(const ToolCallRequest& request,
                                ToolPipeline::ExecutionPhase phase) {
  if (config.observer) {
    config.observer(request, phase);
  }
}

namespace {

ToolOutcome DynamicResultToOutcome(const ToolCallRequest& req,
                                   pike::Result<DynamicToolResult> res) {
  if (!res.has_value()) {
    if (res.error().code == pike::ErrorCode::kCancelled) {
      return detail::FailOutcome(
          req,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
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

struct AsyncToolCallState {
  std::move_only_function<void(ToolOutcome)> on_complete{};
  ToolCallRequest request{};
  bool done{false};
};

template <typename ImplT>
pike::AsyncOp MakeCancellableToolOp(
    ImplT& impl, const std::shared_ptr<bool>& is_alive,
    const std::shared_ptr<AsyncToolCallState>& state, pike::OpId op,
    std::move_only_function<void()> inner_cancel) {
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [&impl, is_alive, state,
           inner_cancel = std::move(inner_cancel)]() mutable {
            if (inner_cancel) {
              auto fn = std::move(inner_cancel);
              fn();
            }
            if (!state->done) {
              state->done = true;
              ToolOutcome cancelled = detail::FailOutcome(
                  state->request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                  "Operation aborted"));
              if (*is_alive) {
                impl.Notify(state->request,
                            ToolPipeline::ExecutionPhase::kFinished);
              }
              if (auto cb = std::move(state->on_complete)) {
                cb(std::move(cancelled));
              }
            }
          },
  };
}

}  // namespace

pike::AsyncOp ToolPipeline::Impl::StartDynamicCall(
    const detail::ValidatedCall& call, SingleToolCallback on_complete) {
  if (call.dynamic == nullptr || !call.dynamic->start) {
    if (on_complete) {
      on_complete(detail::FailOutcome(
          call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                        "dynamic tool '" + call.request.name +
                                            "' has no registry entry")));
    }
    return {};
  }
  Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
  auto state = std::make_shared<AsyncToolCallState>(AsyncToolCallState{
      .on_complete = std::move(on_complete),
      .request = call.request,
  });
  const std::shared_ptr<bool> is_alive = alive;
  pike::AsyncOp dyn_op = call.dynamic->start(
      call.request,
      [this, is_alive, state](pike::Result<DynamicToolResult> res) {
        if (state->done || !*is_alive) {
          return;
        }
        state->done = true;
        ToolOutcome outcome =
            DynamicResultToOutcome(state->request, std::move(res));
        Notify(state->request, ToolPipeline::ExecutionPhase::kFinished);
        if (auto cb = std::move(state->on_complete)) {
          cb(std::move(outcome));
        }
      });
  if (state->done) {
    return {};
  }
  return MakeCancellableToolOp(*this, is_alive, state, dyn_op.op,
                               std::move(dyn_op.cancel));
}

const BashSessionEnv& ToolPipeline::Impl::ResolveBashSessionEnv(
    const ToolBatchContext& context) const noexcept {
  return context.bash_session_env.has_value() ? *context.bash_session_env
                                              : config.bash_session_env;
}

std::string ToolPipeline::Impl::ResolveCodemodeStoreJson(
    const ToolBatchContext& context) const {
  if (context.codemode_store_json.has_value() &&
      !context.codemode_store_json->empty()) {
    return *context.codemode_store_json;
  }
  return "{}";
}

pike::AsyncOp ToolPipeline::Impl::StartBashCall(
    const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
    SingleToolCallback on_complete) {
  const auto& args = std::get<detail::BashArgs>(call.args);
  const pike::EventLoop::Milliseconds timeout =
      detail::BashTimeout(args, config);
  const auto started_at = pike::EventLoop::Now();
  pike::ProcDriver::SpawnConfig spawn_cfg{
      .max_output_bytes = config.max_output_bytes,
      .retain_output = false,
      .deadline = started_at + timeout,
      .working_directory = config.workspace_root,
  };
  detail::ApplyBashSessionEnv(spawn_cfg, bash_env);
  Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);

  struct BashCallState {
    explicit BashCallState(detail::BashOutputLimits limits)
        : accumulator(limits) {}
    detail::BashOutputAccumulator accumulator;
    pike::OpId proc_op{0};
    bool drain_killed{false};
  };
  auto state = std::make_shared<AsyncToolCallState>(AsyncToolCallState{
      .on_complete = std::move(on_complete),
      .request = call.request,
  });
  auto bash = std::make_shared<BashCallState>(detail::BashOutputLimits{
      .max_bytes = config.max_output_bytes,
  });
  const std::shared_ptr<bool> is_alive = alive;
  auto spawned = procs.Spawn(
      {"/bin/sh", "-c", args.command}, std::move(spawn_cfg),
      [this, is_alive, state, bash](pike::ProcDriver::Stream stream,
                                    std::string_view data) {
        if (state->done || !*is_alive) {
          return;
        }
        bash->accumulator.Append(stream, data);
        if (config.output_observer && !bash->accumulator.IsBinary() &&
            !bash->accumulator.DrainLimitReached()) {
          config.output_observer(ToolOutputChunk{
              .tool_call_id = state->request.id,
              .tool_name = state->request.name,
              .stream = stream == pike::ProcDriver::Stream::kStdout
                            ? ToolOutputStream::kStdout
                            : ToolOutputStream::kStderr,
              .text = std::string{data},
          });
        }
        if (bash->accumulator.DrainLimitReached() && !bash->drain_killed) {
          bash->drain_killed = true;
          if (bash->proc_op != 0) {
            (void)procs.Cancel(bash->proc_op);
          }
        }
      },
      [this, is_alive, state, timeout, started_at, bash](
          pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        if (state->done || !*is_alive) {
          return;
        }
        state->done = true;
        const double wall =
            std::chrono::duration<double>(pike::EventLoop::Now() - started_at)
                .count();
        const detail::BashOutputResult governed = bash->accumulator.Finish();
        ToolOutcome tool = detail::BashOutcome(state->request, outcome,
                                               governed, timeout, wall);
        Notify(state->request, ToolPipeline::ExecutionPhase::kFinished);
        if (auto cb = std::move(state->on_complete)) {
          cb(std::move(tool));
        }
      });
  if (!spawned.has_value()) {
    state->done = true;
    ToolOutcome fail =
        detail::FailOutcome(state->request, std::move(spawned.error()));
    if (*is_alive) {
      Notify(state->request, ToolPipeline::ExecutionPhase::kFinished);
    }
    if (auto cb = std::move(state->on_complete)) {
      cb(std::move(fail));
    }
    return {};
  }
  const pike::OpId proc_op = *spawned;
  bash->proc_op = proc_op;
  if (bash->accumulator.DrainLimitReached() && !state->done) {
    bash->drain_killed = true;
    (void)procs.Cancel(proc_op);
  }
  return MakeCancellableToolOp(*this, is_alive, state, proc_op,
                               [this, is_alive, proc_op]() {
                                 if (*is_alive) {
                                   (void)procs.Cancel(proc_op);
                                 }
                               });
}

pike::AsyncOp ToolPipeline::Impl::StartSearchCall(
    const detail::ValidatedCall& call, SingleToolCallback on_complete) {
  Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
  auto state = std::make_shared<AsyncToolCallState>(AsyncToolCallState{
      .on_complete = std::move(on_complete),
      .request = call.request,
  });
  const std::shared_ptr<bool> is_alive = alive;
  auto finish = [this, is_alive, state](pike::Result<std::string> res) {
    if (state->done || !*is_alive) {
      return;
    }
    state->done = true;
    Notify(state->request, ToolPipeline::ExecutionPhase::kFinished);
    ToolOutcome outcome =
        res.has_value()
            ? detail::OkOutcome(state->request, std::move(*res))
            : detail::FailOutcome(state->request, std::move(res.error()));
    if (auto cb = std::move(state->on_complete)) {
      cb(std::move(outcome));
    }
  };
  pike::AsyncOp op =
      call.spec->kind == detail::ToolKind::kGrep
          ? detail::StartGrep(loop, procs,
                              std::get<detail::GrepParams>(call.args),
                              call.resolved_path, std::move(finish))
          : detail::StartFind(loop, procs,
                              std::get<detail::FindParams>(call.args),
                              call.resolved_path, std::move(finish));
  if (state->done) {
    return {};
  }
  return MakeCancellableToolOp(*this, is_alive, state, op.op,
                               std::move(op.cancel));
}

// ---- ToolPipeline public facade ---------------------------------------------

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

ToolPipeline::~ToolPipeline() = default;

void ToolPipeline::SetExecutionObserver(ExecutionObserver observer) {
  impl_->config.observer = std::move(observer);
}

void ToolPipeline::SetOutputObserver(OutputObserver observer) {
  impl_->config.output_observer = std::move(observer);
}

void ToolPipeline::SetToolsActivatedObserver(ToolsActivatedObserver observer) {
  impl_->config.tools_activated_observer = std::move(observer);
}

void ToolPipeline::SetCodemodeModelBridge(
    std::optional<CodemodeModelBridge> bridge) {
  impl_->codemode_model_bridge = std::move(bridge);
}

void ToolPipeline::SetCodemodeConfig(std::string mode,
                                     std::size_t inline_budget) {
  const std::string normalized =
      mode == "only" ? std::string{"only"} : std::string{"on"};
  impl_->config.selection.codemode_mode = normalized;
  impl_->selection.codemode_mode = normalized;
  if (inline_budget > 0) {
    impl_->config.selection.codemode_inline_budget = inline_budget;
    impl_->selection.codemode_inline_budget = inline_budget;
  }
}

bool ToolPipeline::Cancel(pike::OpId batch_op) {
  const auto it = impl_->active_batches.find(batch_op);
  if (it == impl_->active_batches.end()) {
    return false;
  }
  const std::shared_ptr<Impl::BatchState> batch = it->second;
  batch->Cancel();
  return true;
}

std::size_t ToolPipeline::CancelActive() {
  std::size_t cancelled = 0;
  if (impl_->sandbox->CancelActive()) {
    ++cancelled;
  }
  cancelled += impl_->CancelAllHostJobs();
  if (!impl_->active_batches.empty()) {
    std::vector<std::shared_ptr<Impl::BatchState>> batches;
    batches.reserve(impl_->active_batches.size());
    for (const auto& [op, batch] : impl_->active_batches) {
      (void)op;
      batches.push_back(batch);
    }
    for (const auto& batch : batches) {
      if (!batch->cancelled) {
        batch->Cancel();
        ++cancelled;
      }
    }
  }
  cancelled += impl_->procs.CancelAll();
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

void ToolPipeline::ApplyMcpAutoActivation(bool has_codemode_mcp,
                                          bool has_deferred_mcp,
                                          bool auto_enable_codemode) {
  impl_->ApplyMcpAutoActivation(has_codemode_mcp, has_deferred_mcp,
                                auto_enable_codemode);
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
  if (detail::FindTool(tool.schema.name) != nullptr) {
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
  return detail::FindTool(name) != nullptr ||
         impl_->FindDynamic(name) != nullptr;
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    BatchCallback on_complete) {
  return StartBatch(calls, ToolBatchContext{}, std::move(on_complete));
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    ToolBatchContext context,
                                    BatchCallback on_complete) {
  const pike::OpId op = impl_->loop.CreateOp();
  auto batch = std::make_shared<Impl::BatchState>();
  batch->impl = impl_.get();
  batch->alive = impl_->alive;
  batch->op = op;
  batch->context = std::move(context);
  batch->on_complete = std::move(on_complete);
  batch->outcomes.resize(calls.size());

  if (const std::optional<pike::Error>& config_error = impl_->config_error;
      config_error.has_value()) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      batch->outcomes[i] = detail::FailOutcome(calls[i], *config_error);
    }
    batch->Finish();
    return op;
  }

  // Stage 1 (Validate) and Stage 2 (Authorize).
  batch->validated.resize(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = impl_->Validate(calls[i], /*from_codemode=*/false);
    if (!checked.has_value()) {
      batch->outcomes[i] =
          detail::FailOutcome(calls[i], std::move(checked.error()));
      continue;
    }
    if (const pike::Status auth = impl_->AuthorizeCall(*checked);
        !auth.has_value()) {
      batch->outcomes[i] = detail::FailOutcome(calls[i], auth.error());
      continue;
    }
    batch->validated[i] = std::move(*checked);
  }

  // Stage 3 (Schedule): maximal read-only built-in groups run concurrently;
  // write/edit/bash/dynamic/codemode/tool_search keep strict serial order.
  for (std::size_t i = 0; i < batch->validated.size();) {
    const std::optional<detail::ValidatedCall>& current = batch->validated[i];
    if (!current.has_value()) {
      ++i;
      continue;
    }
    if (current->spec != nullptr && current->spec->read_only) {
      const std::size_t begin = i;
      while (i < batch->validated.size()) {
        const std::optional<detail::ValidatedCall>& next = batch->validated[i];
        if (!next.has_value() || next->spec == nullptr ||
            !next->spec->read_only) {
          break;
        }
        ++i;
      }
      batch->schedule.push_back(
          Impl::ScheduleStep{.kind = Impl::ScheduleStepKind::kReadGroup,
                             .begin = begin,
                             .end = i});
    } else {
      batch->schedule.push_back(Impl::ScheduleStep{
          .kind = Impl::ScheduleStepKind::kSerial, .begin = i, .end = i + 1});
      ++i;
    }
  }

  // Stage 4 (Execute) asynchronously on the reactor.
  impl_->active_batches.emplace(op, batch);
  batch->Advance();
  return op;
}

}  // namespace pike::tools
