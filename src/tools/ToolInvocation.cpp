#include "ToolInvocation.hpp"

#include "BashSpill.hpp"
#include "ExecutionPolicyInternal.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"

#include <limits.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {
namespace {

using SingleToolCallback = std::move_only_function<void(ToolOutcome)>;
using detail::CancelledOutcome;
using detail::RunMaybeOffloaded;

struct NestedBashResultWire {
  std::string output{};
  int exit_code{0};
  std::string execution_stop{};
  bool truncated{false};
  std::optional<std::string> spill_path{};
  std::uint64_t wall_time_ms{0};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = NestedBashResultWire;
    return std::tuple{
        Field("output", &T::output),
        Field("exit_code", &T::exit_code),
        Field("execution_stop", &T::execution_stop),
        Field("truncated", &T::truncated),
        Field("spill_path", &T::spill_path),
        Field("wall_time_ms", &T::wall_time_ms),
    };
  }
};

static_assert(pike::json::IsValidWireStruct<NestedBashResultWire>());

ToolOutcome DynamicResultToOutcome(const ToolCallRequest& req,
                                   pike::Result<DynamicToolResult> res) {
  if (!res.has_value()) {
    return res.error().code == pike::ErrorCode::kCancelled
               ? CancelledOutcome(req)
               : detail::FailOutcome(req, std::move(res.error()));
  }
  ToolOutcome out =
      res->is_error ? detail::FailOutcome(
                          req,
                          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                          res->content),
                          res->content)
                    : detail::OkOutcome(req, std::move(res->content));
  out.content_blocks = std::move(res->content_blocks);
  out.structured_json = std::move(res->structured_json);
  return out;
}

template <typename StartFn>
auto AwaitAsyncTool(
    ToolCallRequest request, StartFn&& start_fn, pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::forward<StartFn>(start_fn),
      [request = std::move(request)]() { return CancelledOutcome(request); },
      std::move(token), cancel_mode);
}

template <typename OwnerT, typename StartFn>
auto AwaitOwnedAsyncTool(
    pike::WeakHandle<OwnerT> owner, ToolCallRequest request, StartFn&& start_fn,
    pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::move(owner), std::forward<StartFn>(start_fn),
      [request = std::move(request)]() { return CancelledOutcome(request); },
      std::move(token), cancel_mode);
}

template <typename ImplT>
ToolOutcome ExecuteToolSearch(const ImplT& impl, const ToolCallRequest& request,
                              const detail::ToolSearchArgs& args) {
  std::unordered_set<std::string> active_set(impl.active_tools.begin(),
                                             impl.active_tools.end());
  std::vector<const DynamicTool*> candidates;
  std::optional<std::string_view> single_ns;
  bool multi_ns = false;
  for (const auto& entry : impl.dynamic_tools) {
    const bool is_searchable = entry->exposure == ToolExposure::kDeferred ||
                               entry->exposure == ToolExposure::kCodemode;
    if (!is_searchable || active_set.contains(entry->schema.name) ||
        impl.IsExcludedBySelection(entry->schema.name) ||
        impl.IsExcludedByCliTools(entry->schema.name, true)) {
      continue;
    }
    candidates.push_back(entry.get());
    const std::string_view ns_name =
        entry->tool_namespace ? std::string_view{entry->tool_namespace->name}
                              : std::string_view{};
    if (!single_ns.has_value()) {
      single_ns = ns_name;
    } else if (*single_ns != ns_name) {
      multi_ns = true;
    }
  }
  // When every candidate belongs to the same namespace, suppress namespace_text
  // so shared namespace tokens do not match every candidate or flatten IDF.
  const bool include_ns = multi_ns || candidates.size() < 2U;

  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string_view, const DynamicTool*> by_name;
  docs.reserve(candidates.size());
  by_name.reserve(candidates.size());
  for (const DynamicTool* entry : candidates) {
    const auto& ns = entry->tool_namespace;
    const bool use_ns = include_ns && ns.has_value();
    docs.push_back(detail::CreateToolSearchDocument(
        entry->schema.name, entry->schema.description,
        entry->schema.parameters_json,
        use_ns ? std::string_view{ns->name} : std::string_view{},
        use_ns ? std::string_view{ns->description} : std::string_view{},
        use_ns ? std::string_view{ns->instructions} : std::string_view{}));
    by_name.emplace(entry->schema.name, entry);
  }

  const auto matches = detail::RankToolSearch(
      args.query, docs, static_cast<std::size_t>(args.limit));
  if (matches.empty()) {
    return detail::OkOutcome(request, "No matching tools found.");
  }

  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("tools");
  for (const auto& m : matches) {
    const auto it = by_name.find(m.name);
    if (it == by_name.end() || it->second == nullptr) continue;
    const DynamicTool& dyn = *it->second;
    w.BeginObject();
    w.Field("name", dyn.schema.name);
    w.Field("description", dyn.schema.description);
    w.RawField("inputSchema",
               dyn.schema.parameters_json.empty()
                   ? std::string_view{R"({"type":"object"})"}
                   : std::string_view{dyn.schema.parameters_json});
    if (dyn.output_schema_json.has_value() &&
        !dyn.output_schema_json->empty()) {
      w.RawField("outputSchema", *dyn.output_schema_json);
    }
    w.EndObject();
  }
  w.EndArray();
  w.Field("usage",
          "Invoke any returned tool via tool_call({\"name\": \"<tool_name>\", "
          "\"arguments\": {...}}).");
  w.EndObject();
  std::string body = w.Finish();
  ToolOutcome out = detail::OkOutcome(request, body);
  out.structured_json = std::move(body);
  return out;
}

std::optional<std::pair<std::string, read_kernel::FileIdentity>>
StatCanonicalRegularFile(const std::string& resolved_path) {
  std::array<char, PATH_MAX> buf{};
  if (::realpath(resolved_path.c_str(), buf.data()) == nullptr) {
    return std::nullopt;
  }
  struct stat st{};
  if (::stat(buf.data(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
  const std::int64_t mtime_ns =
      static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(st.st_mtim.tv_nsec);
  return std::pair<std::string, read_kernel::FileIdentity>{
      std::string{buf.data()},
      read_kernel::FileIdentity{
          .dev = static_cast<std::uint64_t>(st.st_dev),
          .ino = static_cast<std::uint64_t>(st.st_ino),
          .size = static_cast<std::uint64_t>(st.st_size),
          .mtime_ns = mtime_ns,
      },
  };
}

std::optional<std::string> ExtractReadImageJson(const ToolOutcome& outcome,
                                                std::string_view display_path) {
  const pike::ai::ImageBlock* img = nullptr;
  for (const pike::ai::ContentBlock& blk : outcome.content_blocks) {
    if (const auto* ib = std::get_if<pike::ai::ImageBlock>(&blk)) {
      img = ib;
      break;
    }
  }
  if (img == nullptr) return std::nullopt;
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "image");
  w.Field("path", display_path);
  w.Field("mimeType", img->mime_type);
  w.Field("data", img->data);
  if (const std::size_t nl = outcome.content.find('\n');
      nl != std::string::npos && nl + 1U < outcome.content.size()) {
    w.Field("note", std::string_view{outcome.content}.substr(nl + 1U));
  }
  w.EndObject();
  return w.Finish();
}

ToolOutcome MapBashOutcomeForScript(
    const ToolCallRequest& req, pike::Result<bash_kernel::BashOutcome> res) {
  if (!res.has_value()) {
    return detail::FailOutcome(req, std::move(res.error()));
  }
  auto fail = [&](std::string message,
                  pike::ErrorCode code =
                      pike::ErrorCode::kToolExecutionFailed) {
    return detail::FailOutcome(req, pike::MakeError(code, std::move(message)));
  };
  const bash_kernel::BashOutcome& outcome = *res;
  auto serialize_resolved = [&](int exit_code, std::string_view stop_name) {
    const NestedBashResultWire wire{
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
    if (json.empty()) return fail("bash: failed to serialize script result");
    ToolOutcome out = detail::OkOutcome(req, {});
    out.structured_json = std::move(json);
    return out;
  };

  return std::visit(
      [&](const auto& s) -> ToolOutcome {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, bash_kernel::Exited>) {
          return serialize_resolved(s.exit_code, "exited");
        } else if constexpr (std::same_as<T, bash_kernel::OrphanedPipe>) {
          return serialize_resolved(s.shell_exit_code, "orphaned_pipe");
        } else if constexpr (std::same_as<T, bash_kernel::TimedOut>) {
          const std::uint64_t ms = s.timeout_ms > 0U
                                       ? s.timeout_ms
                                       : outcome.timeout_ms.value_or(0U);
          std::string msg = "Command timed out after " +
                            bash_kernel::FormatDurationSeconds(ms);
          if (!outcome.output.body.empty()) {
            msg += "\n" + outcome.output.body;
          }
          return fail(std::move(msg));
        } else if constexpr (std::same_as<T, bash_kernel::Aborted>) {
          return fail("Command aborted", pike::ErrorCode::kCancelled);
        } else if constexpr (std::same_as<T, bash_kernel::SpawnFailed>) {
          return fail(s.detail.empty()
                          ? std::string{"bash: failed to spawn subprocess"}
                          : s.detail);
        } else if constexpr (std::same_as<T, bash_kernel::Signaled>) {
          const std::string sig_name = !s.signal_name.empty()
                                           ? s.signal_name
                                           : bash_kernel::SignalName(s.signal);
          return fail("Command terminated by signal " + sig_name + " (" +
                      std::to_string(128 + s.signal) + ")");
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      outcome.stop);
}

detail::ReadExecutionOptions ScriptReadOptions(
    const detail::ValidatedCall& call) {
  const bool structured = std::get<detail::ReadArgs>(call.args).structured;
  return {.supports_image_input = false,
          .structured_content = structured,
          .raw_script_text = !structured,
          .max_chars = codemode::kNestedBashMaxOutputBytes};
}

bool HasOutputSchema(const detail::ValidatedCall& call) {
  return call.dynamic != nullptr &&
         call.dynamic->output_schema_json.has_value() &&
         !pike::TrimAscii(*call.dynamic->output_schema_json).empty();
}

// Takes the JSON value a script should receive out of `outcome`, if any. A tool
// with an output schema returns its structured result even when it failed.
std::optional<std::string> TakeScriptJson(const detail::ValidatedCall& call,
                                          bool has_output_schema,
                                          ToolOutcome& outcome) {
  if (call.spec == nullptr) {
    if (!has_output_schema || !outcome.structured_json.has_value() ||
        pike::TrimAscii(*outcome.structured_json).empty()) {
      return std::nullopt;
    }
    return std::move(outcome.structured_json);
  }
  if (!outcome.success) return std::nullopt;
  if (call.spec->kind == detail::ToolKind::kBash) {
    return std::move(outcome.structured_json);
  }
  const bool content_is_json = std::visit(
      [](const auto& args) {
        using T = std::decay_t<decltype(args)>;
        if constexpr (std::same_as<T, detail::ReadManyArgs> ||
                      std::same_as<T, detail::EditManyArgs>) {
          return true;
        } else if constexpr (requires { args.structured; }) {
          return args.structured;
        } else {
          return false;
        }
      },
      call.args);
  if (content_is_json) return std::move(outcome.content);
  if (const auto* read = std::get_if<detail::ReadArgs>(&call.args)) {
    return ExtractReadImageJson(outcome, read->path);
  }
  return std::nullopt;
}

std::optional<std::string_view> ExtractMcpNamespaceName(
    std::string_view tool_name) noexcept {
  if (!tool_name.starts_with("mcp__")) return std::nullopt;
  const std::size_t sep = tool_name.find("__", 5U);
  if (sep == std::string_view::npos || sep <= 5U) return std::nullopt;
  return tool_name.substr(5U, sep - 5U);
}

std::string ComparableToolKey(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (const char raw : name) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch >= 'A' && ch <= 'Z') {
      out.push_back(static_cast<char>(ch - 'A' + 'a'));
    } else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

template <typename ImplT>
std::optional<std::string> ResolveUniqueDynamicComparable(
    const ImplT& impl, std::string_view raw_name) {
  const std::string wanted = ComparableToolKey(raw_name);
  if (wanted.empty()) return std::nullopt;
  std::optional<std::string> match;
  for (const std::unique_ptr<DynamicTool>& dyn : impl.dynamic_tools) {
    if (ComparableToolKey(dyn->schema.name) == wanted) {
      if (match.has_value()) return std::nullopt;
      match = dyn->schema.name;
    }
  }
  return match;
}

template <typename ImplT>
pike::Task<ToolOutcome> RunBashForScript(pike::WeakHandle<ImplT> owner,
                                         const detail::ValidatedCall& call,
                                         const detail::CallContext& ctx,
                                         pike::CancelToken token) {
  auto res =
      co_await pike::AwaitAsyncOp<pike::Result<bash_kernel::BashOutcome>>(
          [owner, &call,
           &ctx](detail::BashExecutor::RawBashCallback done) -> pike::AsyncOp {
            ImplT* cur = owner.Get();
            if (cur == nullptr) {
              if (done) {
                done(bash_kernel::BashOutcome{.stop = bash_kernel::Aborted{}});
              }
              return {};
            }
            const bash_kernel::BashBudget budget{
                .max_lines = codemode::kNestedBashMaxOutputBytes,
                .max_chars = codemode::kNestedBashMaxOutputBytes,
                .max_est_tokens = codemode::kNestedBashMaxOutputBytes,
                .per_line_cap = codemode::kNestedBashMaxOutputBytes,
            };
            return cur->bash_executor.StartBashForScript(
                call.request, std::get<detail::BashArgs>(call.args),
                ctx.bash_env, budget, std::move(done));
          },
          []() -> pike::Result<bash_kernel::BashOutcome> {
            return bash_kernel::BashOutcome{.stop = bash_kernel::Aborted{}};
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle);
  co_return MapBashOutcomeForScript(call.request, std::move(res));
}

// Rejects each target modified externally since the model last saw it.
template <typename ImplT>
std::vector<detail::EditManyTarget> RejectStaleTargets(
    const ImplT& impl, const detail::EditManyArgs& args,
    std::vector<detail::EditManyTarget> targets) {
  for (std::size_t i = 0U; i < targets.size(); ++i) {
    if (targets[i].rejected.has_value()) continue;
    const detail::EditManyFileEntry& entry = args.files[i];
    if (pike::Status stale = impl.CheckExternalModification(
            targets[i].resolved_path, entry.path,
            entry.content.has_value() ? "overwriting" : "editing");
        !stale.has_value()) {
      targets[i].rejected = std::move(stale.error());
    }
  }
  return targets;
}

// Runs an authorized `read_many` / `edit_many` off-thread and records the
// identity of every file it read or wrote.
template <typename ImplT, typename WorkFn>
pike::Task<ToolOutcome> RunMultiFileWork(pike::WeakHandle<ImplT> owner,
                                         pike::OffloadPool* pool,
                                         ToolCallRequest req,
                                         pike::CancelToken token, WorkFn work) {
  pike::Result<detail::MultiFileOutcome> done =
      pool == nullptr ? work()
                      : co_await pool->Run(std::move(work), std::move(token));
  if (!done.has_value()) {
    co_return detail::UnwrapOffloadedOutcome(
        req, std::unexpected(std::move(done.error())));
  }
  if (auto* cur = owner.Get(); cur != nullptr) {
    for (const std::string& path : done->observed_paths) {
      cur->RecordObservedFile(path);
    }
  }
  co_return std::move(done->outcome);
}

}  // namespace

namespace detail {

std::optional<WriteTarget> ResolveWriteTarget(std::string_view raw_path,
                                              std::string_view workspace_root) {
  const auto resolved = pike::ResolveBestPathToCwd(raw_path, workspace_root);
  if (!resolved.has_value()) return std::nullopt;
  auto canonical = CanonicalizePathFailClosed(*resolved);
  if (!canonical.has_value()) return std::nullopt;
  std::optional<DeviceInode> identity;
  struct stat st{};
  if (::stat(canonical->c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
    identity = DeviceInode{.device = st.st_dev, .inode = st.st_ino};
  }
  return WriteTarget{.canonical_path = std::move(*canonical),
                     .identity = identity};
}

bool WriteTargetsConflict(const WriteTarget& a, const WriteTarget& b) noexcept {
  return IsPathWithinCanonicalRoot(a.canonical_path, b.canonical_path) ||
         IsPathWithinCanonicalRoot(b.canonical_path, a.canonical_path) ||
         (a.identity.has_value() && a.identity == b.identity);
}

}  // namespace detail

void ToolPipeline::Impl::RecordObservedFile(const std::string& resolved_path) {
  if (auto st = StatCanonicalRegularFile(resolved_path); st.has_value()) {
    observed_file_identities.insert_or_assign(std::move(st->first), st->second);
  }
}

pike::Status ToolPipeline::Impl::CheckExternalModification(
    const std::string& resolved_path, std::string_view display_path,
    std::string_view action) const {
  const auto cur = StatCanonicalRegularFile(resolved_path);
  if (!cur.has_value()) {
    return pike::Ok();
  }
  const auto it = observed_file_identities.find(cur->first);
  if (it == observed_file_identities.end()) {
    return pike::Ok();
  }
  if (it->second == cur->second) {
    return pike::Ok();
  }
  return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                    std::string{display_path} +
                        " was modified externally since it was last read; "
                        "re-read the file before " +
                        std::string{action});
}

pike::Status ToolPipeline::Impl::CheckToolCallable(
    std::string_view name, const detail::ToolSpec* spec,
    const DynamicTool* dynamic, detail::CallRoute route) const {
  auto fail = [&](std::string_view why) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool '" + std::string{name} + "' " + std::string{why});
  };
  if (spec == nullptr && dynamic == nullptr) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "unknown tool '" + std::string{name} + "'");
  }
  if (selection.no_tools) return fail("is disabled by tool selection");
  if (IsExcludedBySelection(name)) return fail("is excluded by tool selection");
  if (spec != nullptr && !spec->script_only_parent.empty()) {
    return CheckToolCallable(spec->script_only_parent,
                             detail::FindTool(spec->script_only_parent),
                             nullptr, route);
  }
  const ToolExposure exposure =
      spec != nullptr ? spec->exposure : dynamic->exposure;
  if (exposure == ToolExposure::kHidden) return fail("is hidden");
  if (exposure == ToolExposure::kModelOnly &&
      route != detail::CallRoute::kDirect) {
    return fail(route == detail::CallRoute::kToolCall
                    ? "is model-only and cannot be invoked via tool_call"
                    : "is model-only and cannot be called from codemode");
  }
  if (spec != nullptr && selection.no_builtin_tools &&
      detail::IsCoreBuiltinToolName(name)) {
    return fail("is disabled by tool selection");
  }
  // Deferred and codemode-only dynamic tools are never active, so a positive
  // CLI allowlist has to be enforced here instead.
  const bool undeclared =
      dynamic != nullptr && (exposure == ToolExposure::kDeferred ||
                             exposure == ToolExposure::kCodemode);
  if (IsExcludedByCliTools(name, undeclared)) {
    return fail("is excluded by tool selection");
  }
  if (!undeclared && !IsActiveTool(name)) return fail("is not active");
  return pike::Ok();
}

std::expected<detail::ValidatedCall, detail::PrepareFailure>
ToolPipeline::Impl::PrepareTarget(ToolCallRequest request,
                                  detail::CallRoute route) const {
  const bool for_script = route == detail::CallRoute::kScript;
  if (for_script && detail::FindScriptTool(request.name) == nullptr &&
      FindDynamic(request.name) == nullptr) {
    // Scripts may spell a dynamic tool as a JavaScript identifier.
    if (auto name = ResolveUniqueDynamicComparable(*this, request.name);
        name.has_value()) {
      request.name = std::move(*name);
    }
  }
  auto fail = [&](pike::Error error) {
    return std::unexpected(detail::PrepareFailure{
        .outcome = detail::FailOutcome(request, std::move(error))});
  };
  auto fail_arguments = [&](pike::Error error, std::string_view schema) {
    return std::unexpected(detail::PrepareFailure{
        .outcome = detail::FailOutcome(
            request, std::move(error),
            schema.empty() ? std::string{}
                           : "Expected inputSchema:\n" + std::string{schema}),
        .invalid_arguments = true,
    });
  };
  const detail::ToolSpec* spec = for_script
                                     ? detail::FindScriptTool(request.name)
                                     : FindBuiltin(request.name);
  const DynamicTool* dynamic =
      spec == nullptr ? FindDynamic(request.name) : nullptr;
  if (pike::Status callable =
          CheckToolCallable(request.name, spec, dynamic, route);
      !callable.has_value()) {
    return fail(std::move(callable.error()));
  }
  if (dynamic != nullptr) {
    if (pike::Status valid = detail::ValidateDynamicArgumentsAgainstSchema(
            request.name, request.arguments, dynamic->schema.parameters_json);
        !valid.has_value()) {
      // Scripts get a signature instead.
      return fail_arguments(
          std::move(valid.error()),
          for_script ? std::string_view{} : dynamic->schema.parameters_json);
    }
    return detail::ValidatedCall{.request = std::move(request),
                                 .dynamic = dynamic,
                                 .read_only = dynamic->read_only};
  }
  auto args =
      detail::ValidateBuiltinArguments(spec->kind, request,
                                       {.allow_structured_read = for_script,
                                        .allow_structured_search = for_script});
  if (!args.has_value()) {
    // Built-in schemas are declared up front unless reached by `tool_call`.
    return fail_arguments(std::move(args.error()),
                          route == detail::CallRoute::kToolCall
                              ? spec->parameters_schema
                              : std::string_view{});
  }
  if (const auto* edit_many = std::get_if<detail::EditManyArgs>(&*args);
      edit_many != nullptr &&
      std::ranges::any_of(edit_many->files, [](const auto& file) {
        return file.content.has_value();
      })) {
    // Whole-file entries write, so they need `write` itself to be usable.
    if (pike::Status writable = CheckToolCallable(
            "write", detail::FindTool("write"), nullptr, route);
        !writable.has_value()) {
      writable.error().message = "edit_many: files[].content requires write: " +
                                 writable.error().message;
      return fail(std::move(writable.error()));
    }
  }
  return detail::ValidatedCall{.request = std::move(request),
                               .spec = spec,
                               .args = std::move(*args),
                               .read_only = spec->read_only};
}

std::expected<detail::ValidatedCall, detail::PrepareFailure>
ToolPipeline::Impl::PrepareCall(const ToolCallRequest& request,
                                detail::ResultFor result_for) const {
  auto fail = [&](pike::Error error) {
    return std::unexpected(detail::PrepareFailure{
        .outcome = detail::FailOutcome(request, std::move(error))});
  };
  if (config_error.has_value()) return fail(*config_error);
  if (result_for == detail::ResultFor::kScript) {
    return PrepareTarget(request, detail::CallRoute::kScript);
  }
  auto direct = PrepareTarget(request, detail::CallRoute::kDirect);
  if (!direct.has_value()) return direct;
  const auto* wrapper = std::get_if<detail::ToolCallArgs>(&direct->args);
  if (wrapper == nullptr) return direct;

  if (FindBuiltin(wrapper->name) == nullptr &&
      FindDynamic(wrapper->name) == nullptr) {
    return fail(pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                "unknown tool '" + wrapper->name + "'"));
  }
  const ToolCallRequest target{
      .id = request.id,
      .name = wrapper->name,
      .arguments = wrapper->arguments.has_value() &&
                           !wrapper->arguments->raw_json.empty()
                       ? wrapper->arguments->raw_json
                       : std::string{"{}"},
  };
  auto unwrapped = PrepareTarget(target, detail::CallRoute::kToolCall);
  if (unwrapped.has_value()) {
    unwrapped->is_unwrapped_tool_call = true;
  } else {
    unwrapped.error().outcome.resolved_arguments_json = target.arguments;
  }
  return unwrapped;
}

std::optional<std::string> ToolPipeline::Impl::FindConnectingNamespace(
    const ToolCallRequest& request, detail::ResultFor result_for) const {
  if (!pending_namespaces_provider || !namespace_ready_waiter) {
    return std::nullopt;
  }
  const std::vector<std::string> connecting = pending_namespaces_provider();
  if (connecting.empty()) return std::nullopt;
  std::string name = request.name;
  if (result_for == detail::ResultFor::kModel && name == "tool_call") {
    const auto args =
        detail::ValidateBuiltinArguments(detail::ToolKind::kToolCall, request);
    if (!args.has_value()) return std::nullopt;
    name = std::get<detail::ToolCallArgs>(*args).name;
  }
  const auto wanted = ExtractMcpNamespaceName(name);
  if (!wanted.has_value()) return std::nullopt;
  const auto it = std::ranges::find(connecting, ComparableToolKey(*wanted),
                                    &ComparableToolKey);
  if (it == connecting.end()) return std::nullopt;
  return *it;
}

pike::Task<std::expected<detail::ValidatedCall, detail::PrepareFailure>>
ToolPipeline::Impl::PrepareCallWhenReady(pike::WeakHandle<Impl> owner,
                                         ToolCallRequest request,
                                         detail::ResultFor result_for,
                                         pike::CancelToken token) {
  const Impl* impl = owner.Get();
  if (impl != nullptr && !token.IsCancelled()) {
    if (const auto connecting =
            impl->FindConnectingNamespace(request, result_for);
        connecting.has_value()) {
      // A server that fails to connect leaves the tool unknown, which the
      // checks below report.
      (void)co_await pike::AwaitAsyncOp<bool>(
          [waiter = impl->namespace_ready_waiter, ns = *connecting](
              std::move_only_function<void(bool)> done) -> pike::AsyncOp {
            return waiter(ns, std::move(done));
          },
          []() { return false; }, token);
      impl = owner.Get();
    }
  }
  if (impl == nullptr || token.IsCancelled()) {
    co_return std::unexpected(
        detail::PrepareFailure{.outcome = CancelledOutcome(request)});
  }
  co_return impl->PrepareCall(request, result_for);
}

pike::Status ToolPipeline::Impl::ResolveCallTargets(
    detail::ValidatedCall& call) const {
  if (call.spec == nullptr) {
    // An MCP server may have replaced its tools since the call was prepared.
    call.dynamic = FindDynamic(call.request.name);
    return call.dynamic != nullptr
               ? pike::Ok()
               : pike::Fail(
                     pike::ErrorCode::kToolValidationFailed,
                     "tool '" + call.request.name + "' is no longer available");
  }
  auto resolve = [&](std::string_view raw_path) -> pike::Status {
    PIKE_ASSIGN_OR_RETURN(
        call.resolved_path,
        pike::ResolveBestPathToCwd(raw_path, config.workspace_root));
    return pike::Ok();
  };
  auto opt_or_dot = [](const std::optional<std::string>& p) {
    return (p.has_value() && !p->empty()) ? std::string_view{*p}
                                          : std::string_view{"."};
  };
  switch (call.spec->kind) {
    case detail::ToolKind::kRead:
      return resolve(std::get<detail::ReadArgs>(call.args).path);
    case detail::ToolKind::kWrite:
    case detail::ToolKind::kEdit: {
      const std::string& raw = call.spec->kind == detail::ToolKind::kWrite
                                   ? std::get<detail::WriteArgs>(call.args).path
                                   : std::get<detail::EditArgs>(call.args).path;
      PIKE_TRY(resolve(raw));
      PIKE_ASSIGN_OR_RETURN(call.authorized_identity,
                            detail::InspectFileTarget(call.resolved_path, raw));
      return pike::Ok();
    }
    case detail::ToolKind::kGrep:
      return resolve(opt_or_dot(std::get<detail::GrepParams>(call.args).path));
    case detail::ToolKind::kFind:
      return resolve(opt_or_dot(std::get<detail::FindParams>(call.args).path));
    case detail::ToolKind::kLs:
      return resolve(opt_or_dot(std::get<detail::LsParams>(call.args).path));
    case detail::ToolKind::kReadMany:
      for (const std::string& raw :
           std::get<detail::ReadManyArgs>(call.args).paths) {
        PIKE_TRY(resolve(raw));
        call.read_many_paths.push_back(std::move(call.resolved_path));
      }
      return pike::Ok();
    case detail::ToolKind::kEditMany: {
      const auto& args = std::get<detail::EditManyArgs>(call.args);
      for (const detail::EditManyFileEntry& entry : args.files) {
        PIKE_TRY(resolve(entry.path));
        auto target =
            detail::InspectEditManyTarget(call.resolved_path, entry.path);
        if (!target.has_value()) {
          if (args.atomic) return std::unexpected(std::move(target.error()));
          target = detail::EditManyTarget{
              .resolved_path = call.resolved_path,
              .rejected = std::move(target.error()),
          };
        }
        call.edit_many_targets.push_back(std::move(*target));
      }
      return pike::Ok();
    }
    default:
      return pike::Ok();
  }
}

pike::Task<ToolPipeline::Impl::GateResult>
ToolPipeline::Impl::GateAndAuthorizeCall(pike::WeakHandle<Impl> owner,
                                         ToolApprovalRequest request,
                                         pike::CancelToken token,
                                         ApprovalWaitObserver on_wait_changed) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                         .message = "Operation aborted"};
  }
  const detail::PolicyEvaluation eval =
      detail::EvaluateToolApprovalRequestDetailed(
          impl->execution_policy, impl->session_grants, request);
  if (eval.disposition == PolicyDisposition::kAllow) {
    co_return GateResult{.kind = GateOutcomeKind::kAllow};
  }
  if (eval.disposition == PolicyDisposition::kDeny) {
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message =
            "Tool '" + request.tool_name + "' is denied by execution policy.",
        .reason_code = "execution_policy_deny",
    };
  }
  auto handler = impl->approval_handler;
  if (!handler) {
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message = "Tool '" + request.tool_name +
                   "' requires approval, but no interaction handler is "
                   "attached.",
        .reason_code = "no_interaction_handler",
    };
  }

  struct WaitGuard {
    ApprovalWaitObserver observer;
    bool notified{false};
    explicit WaitGuard(ApprovalWaitObserver obs) : observer(std::move(obs)) {
      if (observer) {
        notified = true;
        observer(true);
      }
    }
    WaitGuard(const WaitGuard&) = delete;
    WaitGuard& operator=(const WaitGuard&) = delete;
    WaitGuard(WaitGuard&&) = delete;
    WaitGuard& operator=(WaitGuard&&) = delete;
    ~WaitGuard() {
      if (notified && observer) {
        observer(false);
      }
    }
  } wait_guard{std::move(on_wait_changed)};

  pike::Result<ToolApprovalDecision> res = co_await handler(request, token);

  Impl* cur = owner.Get();
  if (cur == nullptr || token.IsCancelled()) {
    co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                         .message = "Operation aborted"};
  }
  if (!res.has_value()) {
    if (res.error().code == pike::ErrorCode::kCancelled) {
      co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                           .message = "Operation aborted"};
    }
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message = res.error().message.empty()
                       ? ("Tool '" + request.tool_name +
                          "' denied by execution policy.")
                       : res.error().message,
        .reason_code = "execution_policy_deny",
    };
  }

  switch (res->kind) {
    case ToolApprovalDecisionKind::kAccept:
      co_return GateResult{.kind = GateOutcomeKind::kAllow};
    case ToolApprovalDecisionKind::kAcceptForSession:
      if (!res->session_grants.empty()) {
        detail::AppendUniqueSessionGrants(cur->session_grants,
                                          res->session_grants);
      } else {
        detail::AppendUniqueSessionGrants(cur->session_grants,
                                          request.proposed_session_grants);
      }
      co_return GateResult{.kind = GateOutcomeKind::kAllow};
    case ToolApprovalDecisionKind::kDecline:
      co_return GateResult{
          .kind = GateOutcomeKind::kDeclinedByUser,
          .message = detail::FormatDeclinedMessage(res->feedback),
          .feedback = std::move(res->feedback),
      };
    case ToolApprovalDecisionKind::kCancel:
      co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                           .message = "Operation aborted"};
  }
  co_return GateResult{.kind = GateOutcomeKind::kDeniedByPolicy,
                       .message = "Tool '" + request.tool_name + "' denied.",
                       .reason_code = "unknown_decision"};
}

pike::Task<ToolOutcome> ToolPipeline::Impl::RunToolBody(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const detail::CallContext& ctx, pike::CancelToken token) {
  const bool for_script = ctx.result_for == detail::ResultFor::kScript;
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcome(call.request);
  }
  if (call.spec == nullptr) {
    const DynamicTool* dyn = impl->FindDynamic(call.request.name);
    if (dyn == nullptr || !dyn->start) {
      co_return detail::FailOutcome(
          call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                        "dynamic tool '" + call.request.name +
                                            "' has no registry entry"));
    }
    auto start_fn = dyn->start;
    const ToolCallRequest req = call.request;
    co_return co_await AwaitAsyncTool(
        req,
        [start_fn = std::move(start_fn),
         req](SingleToolCallback done) mutable -> pike::AsyncOp {
          return start_fn(req,
                          [req, done = std::move(done)](
                              pike::Result<DynamicToolResult> res) mutable {
                            if (done)
                              done(DynamicResultToOutcome(req, std::move(res)));
                          });
        },
        std::move(token));
  }

  pike::OffloadPool* pool = impl->config.offload_pool;
  switch (call.spec->kind) {
    case detail::ToolKind::kRead: {
      ToolOutcome out = co_await RunMaybeOffloaded(
          pool, call.request, token,
          [req = call.request, args = std::get<detail::ReadArgs>(call.args),
           resolved = call.resolved_path,
           read_options =
               for_script ? ScriptReadOptions(call) : ctx.read_options,
           stop = token]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteRead(req, args, resolved, read_options, stop);
          });
      if (Impl* cur = owner.Get(); cur != nullptr && out.success) {
        cur->RecordObservedFile(call.resolved_path);
      }
      co_return out;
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
    case detail::ToolKind::kWrite: {
      const auto& write_args = std::get<detail::WriteArgs>(call.args);
      if (const pike::Status stale = impl->CheckExternalModification(
              call.resolved_path, write_args.path, "overwriting");
          !stale.has_value()) {
        co_return detail::FailOutcome(call.request, stale.error());
      }
      ToolOutcome out = co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = write_args, resolved = call.resolved_path,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteWrite(req, args, resolved, auth_id);
          });
      if (Impl* cur = owner.Get(); cur != nullptr && out.success) {
        cur->RecordObservedFile(call.resolved_path);
      }
      co_return out;
    }
    case detail::ToolKind::kEdit: {
      const auto& edit_args = std::get<detail::EditArgs>(call.args);
      if (const pike::Status stale = impl->CheckExternalModification(
              call.resolved_path, edit_args.path, "editing");
          !stale.has_value()) {
        co_return detail::FailOutcome(call.request, stale.error());
      }
      ToolOutcome out = co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = edit_args, resolved = call.resolved_path,
           max_read = impl->config.max_read_bytes,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteEdit(req, args, resolved, max_read, auth_id);
          });
      if (Impl* cur = owner.Get(); cur != nullptr && out.success) {
        cur->RecordObservedFile(call.resolved_path);
      }
      co_return out;
    }
    case detail::ToolKind::kToolSearch:
      co_return ExecuteToolSearch(*impl, call.request,
                                  std::get<detail::ToolSearchArgs>(call.args));
    case detail::ToolKind::kToolCall:
      co_return detail::FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kInternal,
                          "tool_call must be unwrapped during validation"));
    case detail::ToolKind::kCodemode:
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [&call, parent_id = call.request.id, bash_env = ctx.bash_env,
           initial_store = ctx.codemode_store != nullptr
                               ? *ctx.codemode_store
                               : std::map<std::string, std::string>{}](
              Impl& cur, SingleToolCallback done) mutable -> pike::AsyncOp {
            return cur.codemode_executor.StartScript(
                call.request, std::get<detail::CodemodeArgs>(call.args),
                bash_env.session_id,
                cur.BuildCodemodeHost(parent_id, bash_env,
                                      std::move(initial_store)),
                std::move(done));
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle);
    case detail::ToolKind::kGrep:
    case detail::ToolKind::kFind: {
      const bool is_grep = (call.spec->kind == detail::ToolKind::kGrep);
      const bool structured_grep =
          is_grep && std::get<detail::GrepParams>(call.args).structured;
      const ToolCallRequest req = call.request;
      const std::string session_id_copy = ctx.bash_env.session_id;
      ToolOutcome outcome = co_await AwaitAsyncTool(
          req,
          [impl, &call, is_grep,
           req](SingleToolCallback done) -> pike::AsyncOp {
            auto finish = [req, done = std::move(done)](
                              pike::Result<std::string> res) mutable {
              if (!done) return;
              if (res.has_value()) {
                done(detail::OkOutcome(req, std::move(*res)));
              } else if (res.error().code == pike::ErrorCode::kCancelled) {
                done(CancelledOutcome(req));
              } else {
                done(detail::FailOutcome(req, std::move(res.error())));
              }
            };
            return is_grep ? detail::StartGrep(
                                 impl->loop, impl->procs,
                                 std::get<detail::GrepParams>(call.args),
                                 call.resolved_path, std::move(finish),
                                 impl->config.offload_pool,
                                 impl->config.workspace_root)
                           : detail::StartFind(
                                 impl->loop,
                                 std::get<detail::FindParams>(call.args),
                                 call.resolved_path, std::move(finish),
                                 impl->config.offload_pool,
                                 impl->config.workspace_root);
          },
          std::move(token));
      if (Impl* cur = owner.Get();
          cur != nullptr && outcome.success && is_grep && !structured_grep) {
        bash_kernel::MaybeSpillToolOutput(outcome, outcome.content, cur->config,
                                          session_id_copy);
      }
      co_return outcome;
    }
    case detail::ToolKind::kBash:
      if (for_script) {
        co_return co_await RunBashForScript(std::move(owner), call, ctx,
                                            std::move(token));
      }
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [&call, &ctx](Impl& cur, SingleToolCallback done) -> pike::AsyncOp {
            return cur.bash_executor.StartBash(
                call.request, std::get<detail::BashArgs>(call.args),
                ctx.bash_env, std::move(done), cur.IsActiveTool("read"));
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle);
    case detail::ToolKind::kReadMany:
      co_return co_await RunMultiFileWork(
          std::move(owner), pool, call.request, token,
          [req = call.request, args = std::get<detail::ReadManyArgs>(call.args),
           paths = call.read_many_paths,
           stop = token]() -> pike::Result<detail::MultiFileOutcome> {
            return detail::ExecuteReadMany(req, args, paths, stop);
          });
    case detail::ToolKind::kEditMany: {
      const auto& args = std::get<detail::EditManyArgs>(call.args);
      std::vector<detail::EditManyTarget> targets =
          RejectStaleTargets(*impl, args, call.edit_many_targets);
      co_return co_await RunMultiFileWork(
          std::move(owner), pool, call.request, std::move(token),
          [req = call.request, args, targets = std::move(targets),
           max_read = impl->config.max_read_bytes]()
              -> pike::Result<detail::MultiFileOutcome> {
            return detail::ExecuteEditMany(req, args, targets, max_read);
          });
    }
  }
  co_return detail::FailOutcome(
      call.request,
      pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"));
}

pike::Task<detail::CallResult> ToolPipeline::Impl::ExecuteCall(
    pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
    detail::CallContext ctx, pike::CancelToken token) {
  const bool for_script = ctx.result_for == detail::ResultFor::kScript;
  auto finish = [&](ToolOutcome out) {
    if (call.is_unwrapped_tool_call &&
        !out.resolved_arguments_json.has_value()) {
      out.resolved_arguments_json = call.request.arguments;
    }
    return detail::CallResult{.outcome = std::move(out)};
  };
  // A script's calls are reported as progress of the script itself.
  auto notify = [&](ExecutionPhase phase) {
    if (for_script) return;
    if (Impl* cur = owner.Get(); cur != nullptr) {
      if (auto obs = cur->config.observer) obs(call.request, phase);
    }
  };

  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return finish(CancelledOutcome(call.request));
  }
  if (pike::Status resolved = impl->ResolveCallTargets(call);
      !resolved.has_value()) {
    co_return finish(
        detail::FailOutcome(call.request, std::move(resolved.error())));
  }
  if (ctx.skip_unstarted.IsCancelled()) {
    co_return finish(detail::SkippedAfterDeclineOutcome(call.request));
  }
  notify(ExecutionPhase::kStarted);
  impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    notify(ExecutionPhase::kFinished);
    co_return finish(CancelledOutcome(call.request));
  }

  // Either token ends the wait for approval; only `token` ends a running call.
  pike::CancelSource gate_cancel{};
  pike::CancelToken::Registration token_reg{};
  pike::CancelToken::Registration skip_reg{};
  if (token.CanBeCancelled()) {
    token_reg = token.OnCancel([&gate_cancel]() { gate_cancel.Cancel(); });
  }
  if (ctx.skip_unstarted.CanBeCancelled()) {
    skip_reg =
        ctx.skip_unstarted.OnCancel([&gate_cancel]() { gate_cancel.Cancel(); });
  }
  const bool has_output_schema = HasOutputSchema(call);
  GateResult gate = co_await GateAndAuthorizeCall(
      owner,
      detail::BuildApprovalRequestForCall(call, impl->canonical_roots,
                                          for_script, ctx.parent_call_id),
      gate_cancel.Token(), std::move(ctx.on_approval_wait));
  token_reg.Reset();
  skip_reg.Reset();

  ToolOutcome outcome{};
  std::optional<std::string> script_json;
  std::optional<std::string> decline_feedback;
  switch (gate.kind) {
    case GateOutcomeKind::kAllow:
    case GateOutcomeKind::kCancelled:
      if (owner.Alive() && !token.IsCancelled() &&
          ctx.skip_unstarted.IsCancelled()) {
        outcome = detail::SkippedAfterDeclineOutcome(call.request);
      } else if (!owner.Alive() || token.IsCancelled() ||
                 gate.kind == GateOutcomeKind::kCancelled) {
        outcome = CancelledOutcome(call.request);
      } else {
        outcome = co_await RunToolBody(owner, call, ctx, token);
        if (for_script) {
          script_json = TakeScriptJson(call, has_output_schema, outcome);
        }
      }
      break;
    case GateOutcomeKind::kDeniedByPolicy:
      outcome = detail::DeniedByPolicyOutcome(
          call.request, std::move(gate.message), std::move(gate.reason_code));
      break;
    case GateOutcomeKind::kDeclinedByUser:
      outcome = detail::DeclinedByUserOutcome(call.request, gate.feedback);
      decline_feedback = std::move(gate.feedback);
      break;
  }
  notify(ExecutionPhase::kFinished);
  detail::CallResult result = finish(std::move(outcome));
  result.script_json = std::move(script_json);
  result.decline_feedback = std::move(decline_feedback);
  co_return result;
}

}  // namespace pike::tools
