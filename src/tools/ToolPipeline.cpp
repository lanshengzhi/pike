#include "pike/tools/ToolPipeline.hpp"

#include "BashKernelTypes.hpp"
#include "BashPrepare.hpp"
#include "BashRender.hpp"
#include "BashSpill.hpp"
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

#include <array>
#include <cstdio>
#include <filesystem>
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

std::uint64_t CurrentEpochMs() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now);
  return ms.count() > 0 ? static_cast<std::uint64_t>(ms.count()) : 0U;
}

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

// ---- ToolPipeline::Impl core ------------------------------------------------

ToolPipeline::Impl::Impl(pike::EventLoop& loop_ref, Config cfg)
    : loop(loop_ref),
      config(std::move(cfg)),
      procs(loop_ref),
      bg_registry(loop_ref, config.max_background_jobs,
                  config.background_job_started_observer,
                  config.background_job_completed_observer),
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
  auto bash_teardowns = std::move(active_bash_teardowns);
  active_bash_teardowns.clear();
  for (auto& [op, teardown] : bash_teardowns) {
    (void)op;
    if (teardown) {
      teardown();
    }
  }
  (void)bg_registry.TerminateAllForTeardown(/*reset_ids=*/true);
  if (!fallback_spill_dir.empty()) {
    std::error_code ec;
    (void)std::filesystem::remove_all(fallback_spill_dir, ec);
    fallback_spill_dir.clear();
  }
}

void ToolPipeline::Impl::ApplyWorkspaceRoot(std::string root) {
  config_error.reset();
  config.workspace_root = std::move(root);
  if (config.workspace_root.empty()) {
    config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "tool pipeline requires a workspace_root");
    return;
  }
  std::array<char, PATH_MAX> resolved{};
  if (::realpath(config.workspace_root.c_str(), resolved.data()) == nullptr) {
    config_error = pike::MakeError(
        pike::ErrorCode::kInvalidArgument,
        "workspace_root '" + config.workspace_root +
            "' is not an existing directory: " + std::strerror(errno));
    return;
  }
  config.workspace_root = resolved.data();
}

const detail::ToolSpec* ToolPipeline::Impl::FindBuiltin(
    std::string_view name) const noexcept {
  return detail::FindTool(name, config.background_tasks_enabled);
}

std::string_view ToolPipeline::Impl::ParametersSchemaFor(
    const detail::ToolSpec& spec) const noexcept {
  return spec.kind == detail::ToolKind::kBash
             ? detail::BashParametersSchema(config.background_tasks_enabled)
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

bool ToolPipeline::Impl::HasRegisteredTool(std::string_view name) const {
  return FindBuiltin(name) != nullptr || FindDynamic(name) != nullptr;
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
      added.push_back(pike::ai::ToolSchema{
          .name = std::string{spec->name},
          .description = std::string{spec->description},
          .parameters_json = std::string{ParametersSchemaFor(*spec)},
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
    if (spec.requires_background_tasks && !config.background_tasks_enabled) {
      continue;
    }
    if (selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(spec.name,
                                      config.background_tasks_enabled)) {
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
                                 config.background_tasks_enabled);
    } else {
      for (const std::string_view name :
           detail::DefaultActiveToolNames(config.background_tasks_enabled)) {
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
      schemas.push_back(pike::ai::ToolSchema{
          .name = std::string{spec->name},
          .description = std::string{spec->description},
          .parameters_json = std::string{ParametersSchemaFor(*spec)},
      });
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
              .background_tasks_enabled = config.background_tasks_enabled,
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

std::string ToolPipeline::Impl::ResolveNormalizedArtifactsDir() const {
  namespace fs = std::filesystem;
  if (config.artifacts_dir.empty()) {
    return {};
  }
  fs::path base{config.artifacts_dir};
  if (base.is_relative()) {
    if (!config.workspace_root.empty()) {
      base = fs::path{config.workspace_root} / base;
    } else {
      std::error_code ec;
      const fs::path abs = fs::absolute(base, ec);
      if (!ec && !abs.empty()) {
        base = abs;
      }
    }
  }
  base = base.lexically_normal();
  if (base.is_relative()) {
    std::error_code ec;
    const fs::path abs = fs::absolute(base, ec);
    if (!ec && !abs.empty()) {
      base = abs.lexically_normal();
    }
  }
  return base.generic_string();
}

std::string ToolPipeline::Impl::ResolveBashSpillDir(
    std::string_view session_id) {
  namespace fs = std::filesystem;
  const std::string artifacts_root = ResolveNormalizedArtifactsDir();
  if (!artifacts_root.empty()) {
    const fs::path session_dir =
        fs::path{artifacts_root} /
        bash_kernel::SanitizeSpillSegment(session_id, "default");
    return session_dir.generic_string();
  }
  if (!fallback_spill_dir.empty()) {
    return fallback_spill_dir;
  }
  std::error_code ec;
  fs::path tmp_base = fs::temp_directory_path(ec);
  if (ec || tmp_base.empty()) {
    tmp_base = "/tmp";
  }
  std::string tmpl = (tmp_base / "pike-bash-spill-XXXXXX").generic_string();
  if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
    fallback_spill_dir = made;
    return fallback_spill_dir;
  }
  return {};
}

std::vector<std::string> ToolPipeline::Impl::ResolveExtraReadRoots(
    std::string_view session_id) const {
  namespace fs = std::filesystem;
  std::vector<std::string> roots;
  const std::string artifacts_root = ResolveNormalizedArtifactsDir();
  if (!artifacts_root.empty()) {
    const fs::path session_dir =
        fs::path{artifacts_root} /
        bash_kernel::SanitizeSpillSegment(session_id, "default");
    roots.push_back(session_dir.generic_string());
  } else if (!fallback_spill_dir.empty()) {
    roots.push_back(fallback_spill_dir);
  }
  return roots;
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

}  // namespace

struct ToolPipeline::Impl::BashCallState {
  BashCallState(pike::EventLoop& loop_ref, pike::EventLoop::Deadline start_time,
                std::uint64_t start_epoch_ms, std::string display_cmd,
                bash_kernel::BashBudget budget,
                bash_kernel::RollingSpillConfig spill_cfg, ToolCallRequest req,
                SingleToolCallback cb, bool bg_requested,
                std::optional<std::uint64_t> fg_timeout_ms,
                std::optional<std::uint64_t> req_timeout_ms,
                std::optional<std::uint64_t> bg_hard_timeout_ms, bool clamped)
      : loop(loop_ref),
        started_at(start_time),
        started_ms(start_epoch_ms),
        display_command(std::move(display_cmd)),
        shaper(std::make_shared<bash_kernel::OutputShaper>(
            budget, std::move(spill_cfg))),
        request(std::move(req)),
        on_complete(std::move(cb)),
        background_requested(bg_requested),
        foreground_timeout_ms(fg_timeout_ms),
        requested_timeout_ms(req_timeout_ms),
        background_hard_timeout_ms(bg_hard_timeout_ms),
        timeout_clamped(clamped) {}

  void CancelTimers() noexcept {
    if (settle_timer_op != 0) {
      (void)loop.CancelTimer(settle_timer_op);
      settle_timer_op = 0;
    }
    if (detach_timer_op != 0) {
      (void)loop.CancelTimer(detach_timer_op);
      detach_timer_op = 0;
    }
  }

  void HandleOutput(const pike::WeakHandle<Impl>& owner,
                    pike::ProcDriver::Stream stream, std::string_view data) {
    Impl* cur = owner.Get();
    if (cur == nullptr) {
      return;
    }
    if (detached_to_bg) {
      cur->bg_registry.HandleOutput(bg_job_id, data);
      return;
    }
    if (done) {
      return;
    }
    const std::string sanitized = shaper->FeedRaw(data);
    if (cur->config.output_observer && !sanitized.empty() &&
        !shaper->IsBinary()) {
      cur->config.output_observer(ToolOutputChunk{
          .tool_call_id = request.id,
          .tool_name = request.name,
          .stream = stream == pike::ProcDriver::Stream::kStdout
                        ? ToolOutputStream::kStdout
                        : ToolOutputStream::kStderr,
          .text = sanitized,
      });
    }
  }

  void HandleExit(const pike::WeakHandle<Impl>& owner,
                  const pike::ProcDriver::Outcome& outcome) {
    Impl* cur = owner.Get();
    if (cur == nullptr) {
      return;
    }
    if (detached_to_bg) {
      cur->bg_registry.HandleExit(bg_job_id, outcome);
      return;
    }
    if (done) {
      return;
    }
    if (cap_overflow_timeout) {
      std::string notice =
          "[Note: could not auto-background because the maximum of " +
          std::to_string(cap_overflow_max_jobs) +
          " running background jobs is already reached; terminated "
          "synchronously instead]";
      Complete(cur,
               bash_kernel::TimedOut{
                   .timeout_ms = foreground_timeout_ms.value_or(0U),
               },
               std::move(notice));
      return;
    }
    const std::optional<std::uint64_t> effective_timeout_ms =
        background_requested ? background_hard_timeout_ms
                             : foreground_timeout_ms;
    bash_kernel::ExecutionStop stop =
        bash_kernel::MapProcOutcomeToExecutionStop(
            outcome, effective_timeout_ms,
            /*force_timed_out=*/false,
            /*force_aborted=*/interrupt_requested);
    Complete(cur, std::move(stop));
  }

  static void RequestInterrupt(const pike::WeakHandle<Impl>& owner,
                               const std::shared_ptr<BashCallState>& self,
                               pike::OpId target_op) {
    if (self->done || self->detached_to_bg || self->interrupt_requested) {
      return;
    }
    self->interrupt_requested = true;
    self->CancelTimers();
    Impl* cur = owner.Get();
    if (cur == nullptr) {
      self->Complete(nullptr, bash_kernel::Aborted{.still_stopping = false});
      return;
    }
    (void)cur->bg_registry.ProcDriver().Cancel(target_op);
    const pike::EventLoop::Milliseconds settle_wait =
        std::max(pike::EventLoop::Milliseconds{0},
                 cur->config.bash_interrupt_settle_wait);
    self->settle_timer_op = cur->loop.ScheduleTimerAfter(settle_wait, [owner,
                                                                       self]() {
      self->settle_timer_op = 0;
      self->Complete(owner.Get(), bash_kernel::Aborted{.still_stopping = true});
    });
  }

  static void HandleDetachWindowExpired(
      const pike::WeakHandle<Impl>& owner,
      const std::shared_ptr<BashCallState>& self) {
    self->detach_timer_op = 0;
    if (self->done || self->detached_to_bg || self->interrupt_requested) {
      return;
    }
    Impl* cur = owner.Get();
    if (cur == nullptr) {
      return;
    }
    if (!cur->bg_registry.CanAdopt()) {
      self->cap_overflow_max_jobs = cur->bg_registry.MaxJobs();
      if (!self->background_requested) {
        self->cap_overflow_timeout = true;
        (void)cur->bg_registry.ProcDriver().Cancel(self->proc_op);
        return;
      }
      (void)cur->bg_registry.ProcDriver().Cancel(self->proc_op);
      self->done = true;
      self->CancelTimers();
      if (self->proc_op != 0) {
        cur->active_bash_teardowns.erase(self->proc_op);
      }
      if (auto cb = std::move(self->on_complete)) {
        cb(detail::FailOutcome(
            self->request,
            pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                "too many running background jobs (max " +
                    std::to_string(self->cap_overflow_max_jobs) +
                    "): stop one with bash_stop or wait for completion")));
      }
      return;
    }

    self->shaper->MaterializeSpill();
    bash_kernel::BashOutputSummary preview = self->shaper->Snapshot();
    const bool auto_bg = !self->background_requested;
    detail::BackgroundJobRegistry::AdoptSpec spec{
        .tool_call_id = self->request.id,
        .display_command = self->display_command,
        .proc_op = self->proc_op,
        .started_at = self->started_at,
        .started_ms = self->started_ms,
        .auto_backgrounded = auto_bg,
        .foreground_timeout_ms = self->foreground_timeout_ms,
        .requested_timeout_ms = self->requested_timeout_ms,
        .background_hard_timeout_ms = self->background_hard_timeout_ms,
        .timeout_clamped = self->timeout_clamped,
        .shaper = self->shaper,
    };

    // Set detached/done state and remove foreground teardown BEFORE calling
    // `Adopt()`, because `Adopt()` synchronously fires
    // `background_job_started_observer` (which may cancel active foreground
    // batches or destroy `ToolPipeline` re-entrantly).
    std::move_only_function<void()> saved_teardown{};
    if (self->proc_op != 0) {
      if (const auto it = cur->active_bash_teardowns.find(self->proc_op);
          it != cur->active_bash_teardowns.end()) {
        saved_teardown = std::move(it->second);
        cur->active_bash_teardowns.erase(it);
      }
    }
    self->detached_to_bg = true;
    self->done = true;
    self->CancelTimers();

    pike::Result<std::string> adopted = cur->bg_registry.Adopt(
        std::move(spec), /*arm_hard_timeout_timer=*/auto_bg);
    Impl* after_cur = owner.Get();
    if (!adopted.has_value()) {
      self->detached_to_bg = false;
      self->done = false;
      if (after_cur == nullptr) {
        return;
      }
      if (self->proc_op != 0 && saved_teardown) {
        after_cur->active_bash_teardowns.emplace(self->proc_op,
                                                 std::move(saved_teardown));
      }
      self->cap_overflow_timeout = true;
      self->cap_overflow_max_jobs = after_cur->bg_registry.MaxJobs();
      (void)after_cur->bg_registry.ProcDriver().Cancel(self->proc_op);
      return;
    }

    self->bg_job_id = std::move(*adopted);
    if (after_cur == nullptr) {
      return;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        pike::EventLoop::Now() - self->started_at);
    const std::uint64_t wall_ms =
        elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
    const bash_kernel::BashOutcome detach_outcome{
        .stop =
            bash_kernel::Detached{
                .job_id = self->bg_job_id,
                .auto_backgrounded = auto_bg,
            },
        .job_id = self->bg_job_id,
        .wall_time_ms = wall_ms,
        .foreground_timeout_ms = self->foreground_timeout_ms,
        .requested_timeout_ms = self->requested_timeout_ms,
        .background_hard_timeout_ms = self->background_hard_timeout_ms,
        .timeout_clamped = self->timeout_clamped,
        .output = std::move(preview),
    };
    ToolOutcome tool =
        bash_kernel::RenderBashToolOutcome(self->request, detach_outcome);
    if (auto cb = std::move(self->on_complete)) {
      cb(std::move(tool));
    }
  }

  void Complete(Impl* cur, bash_kernel::ExecutionStop stop,
                std::string extra_note = {}) {
    if (done) {
      return;
    }
    done = true;
    CancelTimers();
    if (cur != nullptr && proc_op != 0) {
      cur->active_bash_teardowns.erase(proc_op);
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        pike::EventLoop::Now() - started_at);
    const std::uint64_t wall_ms =
        elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
    const std::string trailing = shaper->FlushLive();
    if (cur != nullptr && cur->config.output_observer && !trailing.empty() &&
        !shaper->IsBinary()) {
      cur->config.output_observer(ToolOutputChunk{
          .tool_call_id = request.id,
          .tool_name = request.name,
          .stream = ToolOutputStream::kStdout,
          .text = trailing,
      });
    }
    bash_kernel::BashOutputSummary summary = shaper->Finish();
    const bash_kernel::BashOutcome bash_outcome{
        .stop = std::move(stop),
        .wall_time_ms = wall_ms,
        .foreground_timeout_ms = foreground_timeout_ms,
        .requested_timeout_ms = requested_timeout_ms,
        .background_hard_timeout_ms = background_hard_timeout_ms,
        .timeout_clamped = timeout_clamped,
        .extra_note = std::move(extra_note),
        .output = std::move(summary),
    };
    ToolOutcome tool =
        bash_kernel::RenderBashToolOutcome(request, bash_outcome);
    if (auto cb = std::move(on_complete)) {
      cb(std::move(tool));
    }
  }

  pike::EventLoop& loop;
  pike::EventLoop::Deadline started_at;
  std::uint64_t started_ms{0};
  std::string display_command{};
  std::shared_ptr<bash_kernel::OutputShaper> shaper;
  ToolCallRequest request;
  SingleToolCallback on_complete;
  bool background_requested{false};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  std::optional<std::uint64_t> background_hard_timeout_ms{};
  bool timeout_clamped{false};
  pike::OpId proc_op{0};
  pike::OpId settle_timer_op{0};
  pike::OpId detach_timer_op{0};
  bool interrupt_requested{false};
  bool detached_to_bg{false};
  std::string bg_job_id{};
  bool cap_overflow_timeout{false};
  std::size_t cap_overflow_max_jobs{0};
  bool done{false};
};

pike::AsyncOp ToolPipeline::Impl::StartBashProcess(
    const pike::WeakHandle<Impl>& owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env,
    std::move_only_function<void(ToolOutcome)> on_complete) {
  Impl* impl = owner.Get();
  if (impl == nullptr) {
    if (on_complete) {
      on_complete(CancelledOutcome(call.request));
    }
    return {};
  }
  const auto& args = std::get<detail::BashArgs>(call.args);
  const tool_wire::BashWire wire{
      .command = args.command,
      .timeout = args.timeout_seconds,
      .background = args.background,
  };
  bash_kernel::BashPrepareConfig prepare_cfg{
      .workspace_root = impl->config.workspace_root,
      .background_tasks_enabled = impl->config.background_tasks_enabled,
      .default_foreground_timeout_ms =
          impl->config.bash_default_timeout.count() > 0
              ? static_cast<std::uint64_t>(
                    impl->config.bash_default_timeout.count())
              : 0U,
      .max_foreground_timeout_ms =
          impl->config.bash_max_foreground_timeout.count() > 0
              ? static_cast<std::uint64_t>(
                    impl->config.bash_max_foreground_timeout.count())
              : bash_kernel::kMaxForegroundYieldMs,
      .background_max_timeout_ms =
          impl->config.bash_background_max_timeout.count() > 0
              ? static_cast<std::uint64_t>(
                    impl->config.bash_background_max_timeout.count())
              : 0U,
      .shell_override = impl->config.bash_shell,
  };
  if (impl->config.bash_execution_policy) {
    const auto& policy = impl->config.bash_execution_policy;
    prepare_cfg.execution_policy =
        [&policy](const bash_kernel::BashRequest& req) {
          const BashExecutionPolicyDecision decision =
              policy(BashExecutionPolicyRequest{
                  .raw_command = req.raw_command,
                  .display_command = req.display_command,
                  .workspace_root = req.workspace_root,
                  .shell_executable = req.shell.executable,
                  .background_requested = req.background_requested,
                  .foreground_timeout_ms = req.foreground_timeout_ms,
                  .background_hard_timeout_ms = req.background_hard_timeout_ms,
              });
          return bash_kernel::ExecutionPolicyDecision{
              .allowed = decision.allowed,
              .deny_reason = decision.deny_reason,
          };
        };
  }
  pike::Result<bash_kernel::BashRequest> prepared =
      bash_kernel::PrepareBashRequest(wire, prepare_cfg, bash_env);
  if (!prepared.has_value()) {
    if (on_complete) {
      on_complete(
          detail::FailOutcome(call.request, std::move(prepared.error())));
    }
    return {};
  }

  if (prepared->background_requested && !impl->bg_registry.CanAdopt()) {
    if (on_complete) {
      on_complete(detail::FailOutcome(
          call.request,
          pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "too many running background jobs (max " +
                  std::to_string(impl->bg_registry.MaxJobs()) +
                  "): stop one with bash_stop or wait for completion")));
    }
    return {};
  }

  std::optional<std::uint64_t> effective_bg_hard_timeout_ms =
      prepared->background_hard_timeout_ms;
  if (!effective_bg_hard_timeout_ms.has_value() &&
      impl->config.background_tasks_enabled &&
      prepare_cfg.background_max_timeout_ms > 0U) {
    effective_bg_hard_timeout_ms = prepare_cfg.background_max_timeout_ms;
  }

  const auto started_at = pike::EventLoop::Now();
  const std::uint64_t started_ms = CurrentEpochMs();
  std::optional<pike::EventLoop::Deadline> deadline{};
  if (!impl->config.background_tasks_enabled) {
    if (prepared->foreground_timeout_ms.has_value()) {
      deadline =
          started_at + pike::EventLoop::Milliseconds{static_cast<std::int64_t>(
                           *prepared->foreground_timeout_ms)};
    }
  } else if (prepared->background_requested) {
    if (effective_bg_hard_timeout_ms.has_value()) {
      deadline = started_at +
                 pike::EventLoop::Milliseconds{
                     static_cast<std::int64_t>(*effective_bg_hard_timeout_ms)};
    }
  }

  pike::ProcDriver::SpawnConfig spawn_cfg{
      .max_output_bytes = impl->config.max_output_bytes,
      .retain_output = false,
      .merge_stderr = true,
      .deadline = deadline,
      .termination_grace = std::max(pike::EventLoop::Milliseconds{0},
                                    impl->config.bash_termination_grace),
      .orphan_pipe_drain_window = std::max(pike::EventLoop::Milliseconds{0},
                                           impl->config.bash_orphan_pipe_drain),
      .working_directory = prepared->workspace_root,
      .env_set = prepared->child_env.env_set,
      .env_unset = prepared->child_env.env_unset,
  };

  const bash_kernel::BashBudget budget{
      .max_lines = impl->config.bash_max_output_lines,
      .max_chars = impl->config.bash_max_output_chars,
      .max_est_tokens = impl->config.bash_max_output_est_tokens,
      .per_line_cap = impl->config.bash_per_line_cap,
  };
  const bash_kernel::RollingSpillConfig spill_cfg{
      .spill_dir = impl->ResolveBashSpillDir(bash_env.session_id),
      .file_stem = call.request.id,
      .compact_watermark_bytes =
          impl->config.bash_spill_compact_watermark_bytes,
      .head_bytes = impl->config.bash_spill_head_bytes,
      .tail_bytes = impl->config.bash_spill_tail_bytes,
  };

  auto bash = std::make_shared<BashCallState>(
      impl->loop, started_at, started_ms, prepared->display_command, budget,
      spill_cfg, call.request, std::move(on_complete),
      prepared->background_requested, prepared->foreground_timeout_ms,
      prepared->requested_timeout_ms, effective_bg_hard_timeout_ms,
      prepared->timeout_clamped);
  auto spawned = impl->bg_registry.ProcDriver().Spawn(
      {prepared->shell.executable, "-c", prepared->raw_command},
      std::move(spawn_cfg),
      [owner, bash](pike::ProcDriver::Stream stream, std::string_view data) {
        bash->HandleOutput(owner, stream, data);
      },
      [owner, bash](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        bash->HandleExit(owner, outcome);
      });
  if (!spawned.has_value()) {
    bash->done = true;
    const bash_kernel::BashOutcome failed_outcome{
        .stop =
            bash_kernel::SpawnFailed{
                .err_no = static_cast<int>(spawned.error().sys_or_http_code),
                .detail = spawned.error().message,
            },
        .foreground_timeout_ms = bash->foreground_timeout_ms,
        .requested_timeout_ms = bash->requested_timeout_ms,
        .background_hard_timeout_ms = bash->background_hard_timeout_ms,
        .timeout_clamped = bash->timeout_clamped,
    };
    if (auto cb = std::move(bash->on_complete)) {
      cb(bash_kernel::RenderBashToolOutcome(bash->request, failed_outcome));
    }
    return {};
  }
  const pike::OpId proc_op = *spawned;
  bash->proc_op = proc_op;

  if (impl->config.background_tasks_enabled) {
    std::optional<pike::EventLoop::Milliseconds> detach_delay{};
    if (prepared->background_requested) {
      detach_delay = std::max(pike::EventLoop::Milliseconds{0},
                              impl->config.bash_background_launch_window);
    } else if (prepared->foreground_timeout_ms.has_value()) {
      detach_delay = pike::EventLoop::Milliseconds{
          static_cast<std::int64_t>(*prepared->foreground_timeout_ms)};
    }
    if (detach_delay.has_value()) {
      bash->detach_timer_op =
          impl->loop.ScheduleTimerAfter(*detach_delay, [owner, bash]() {
            BashCallState::HandleDetachWindowExpired(owner, bash);
          });
    }
  }

  impl->active_bash_teardowns.emplace(proc_op, [bash]() {
    bash->Complete(nullptr, bash_kernel::Aborted{.still_stopping = true});
  });
  return pike::AsyncOp{
      .op = proc_op,
      .cancel =
          [owner, bash, proc_op]() {
            BashCallState::RequestInterrupt(owner, bash, proc_op);
          },
  };
}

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
      if (read_options.confined_read_root.has_value()) {
        read_options.extra_read_roots =
            impl->ResolveExtraReadRoots(bash_env.session_id);
      }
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

    case detail::ToolKind::kGrep:
    case detail::ToolKind::kFind:
      co_return co_await RunSearchTool(std::move(owner), call, bash_env,
                                       std::move(token));

    case detail::ToolKind::kBash:
      co_return co_await AwaitAsyncTool(
          call.request,
          [owner = std::move(owner), &call,
           &bash_env](SingleToolCallback done) -> pike::AsyncOp {
            return StartBashProcess(owner, call, bash_env, std::move(done));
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
            return cur->bg_registry.StartStopJob(
                target_id,
                [req, done = std::move(done)](
                    pike::Result<detail::BackgroundJobRegistry::StopResult>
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
      .confined_read_root = std::move(context.confined_read_root),
      .image_processor = std::move(context.read_image_processor),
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
  impl_->config.output_observer = std::move(observer);
}

void ToolPipeline::SetToolsActivatedObserver(ToolsActivatedObserver observer) {
  impl_->config.tools_activated_observer = std::move(observer);
}

void ToolPipeline::SetBackgroundJobStartedObserver(
    BackgroundJobStartedObserver observer) {
  impl_->config.background_job_started_observer = observer;
  impl_->bg_registry.SetStartedObserver(std::move(observer));
}

void ToolPipeline::SetBackgroundJobCompletedObserver(
    BackgroundJobCompletedObserver observer) {
  impl_->config.background_job_completed_observer = observer;
  impl_->bg_registry.SetCompletedObserver(std::move(observer));
}

bool ToolPipeline::HasActiveBackgroundJobs() const {
  return impl_->bg_registry.HasActiveJobs();
}

std::vector<BackgroundJobSnapshot> ToolPipeline::ActiveBackgroundJobs() const {
  return impl_->bg_registry.ActiveSnapshots();
}

pike::Task<pike::Result<BackgroundJobCompleted>>
ToolPipeline::StopBackgroundJob(std::string job_id) {
  return impl_->bg_registry.StopJob(std::move(job_id));
}

pike::Task<std::vector<BackgroundJobCompleted>>
ToolPipeline::StopAllBackgroundJobs() {
  return impl_->bg_registry.StopAllJobs();
}

std::vector<BackgroundJobSnapshot>
ToolPipeline::TerminateAllBackgroundJobsForTeardown(bool reset_ids) {
  return impl_->bg_registry.TerminateAllForTeardown(reset_ids);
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
        !impl_->config.background_tasks_enabled) {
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
