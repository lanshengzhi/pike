#include "ToolInvocation.hpp"

#include "BashSpill.hpp"
#include "ExecutionPolicyInternal.hpp"
#include "HookOutcomeBlocks.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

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
#include <span>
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
using detail::NotStartedCancelledOutcome;
using detail::RunMaybeOffloaded;
using pike::ai::ToolEffect;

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
                                   pike::Result<DynamicToolResult>& res,
                                   bool is_mcp_tool, bool is_read_only) {
  if (!res.has_value()) {
    return res.error().code == pike::ErrorCode::kCancelled
               ? CancelledOutcome(req, ToolEffect::kUnknown)
               : detail::FailOutcome(req, std::move(res.error()), {},
                                     ToolEffect::kUnknown);
  }
  const ToolEffect eff = res->effect.value_or(
      res->is_error
          ? ToolEffect::kUnknown
          : (is_mcp_tool ? (is_read_only ? ToolEffect::kUnknown
                                         : ToolEffect::kTookEffect)
                         : (is_read_only ? ToolEffect::kDefinitelyNoEffect
                                         : ToolEffect::kTookEffect)));
  ToolOutcome out =
      res->is_error ? detail::FailOutcome(
                          req,
                          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                          res->content),
                          res->content, eff)
                    : detail::OkOutcome(req, std::move(res->content), eff);
  out.content_blocks = std::move(res->content_blocks);
  out.structured_json = std::move(res->structured_json);
  out.record_details_json = std::move(res->record_details_json);
  return out;
}

template <typename StartFn>
auto AwaitAsyncTool(
    ToolCallRequest request, StartFn&& start_fn, pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate,
    ToolEffect cancel_effect = ToolEffect::kUnknown) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::forward<StartFn>(start_fn),
      [request = std::move(request), cancel_effect]() {
        return CancelledOutcome(request, cancel_effect);
      },
      std::move(token), cancel_mode);
}

template <typename OwnerT, typename StartFn>
auto AwaitOwnedAsyncTool(
    pike::WeakHandle<OwnerT> owner, ToolCallRequest request, StartFn&& start_fn,
    pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate,
    ToolEffect cancel_effect = ToolEffect::kUnknown) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::move(owner), std::forward<StartFn>(start_fn),
      [request = std::move(request), cancel_effect]() {
        return CancelledOutcome(request, cancel_effect);
      },
      std::move(token), cancel_mode);
}

std::string_view McpToolOwner(const DynamicTool& tool) {
  if (tool.tool_namespace && tool.tool_namespace->name.starts_with("mcp__"))
    return std::string_view{tool.tool_namespace->name}.substr(5);
  if (tool.mcp_server) return *tool.mcp_server;
  // A manually registered dynamic tool can lack MCP metadata.
  std::string_view name = tool.schema.name;
  if (!name.starts_with("mcp__")) return {};
  name.remove_prefix(5);
  return name.substr(0, name.find("__"));
}

// Server names can themselves contain "__". Keep the longest whole namespace
// from the live catalog or the connecting servers. The view borrows the query,
// never a catalog entry that may be replaced while waiting.
std::optional<std::string_view> ResolveMcpNamespace(
    std::string_view query, const detail::ToolSelection& selection,
    std::span<const std::string> pending) {
  if (!query.starts_with("mcp__")) return std::nullopt;
  query.remove_prefix(5);
  if (query.empty()) return std::nullopt;
  std::size_t length = 0;
  const auto consider = [&](std::string_view ns) {
    if (ns.size() > length && query.starts_with(ns) &&
        (query == ns || query.substr(ns.size()).starts_with("__")))
      length = ns.size();
  };
  for (const auto& ns : pending) consider(ns);
  for (const auto& tool : selection.Catalog()) consider(McpToolOwner(*tool));
  // An unknown qualified query must not fall back to an unqualified search.
  return length == 0 ? query : query.substr(0, length);
}

template <typename ImplT>
ToolOutcome ExecuteToolSearch(ImplT& impl, const ToolCallRequest& request,
                              const detail::ToolSearchArgs& args,
                              std::optional<std::string_view> wanted) {
  std::vector<const DynamicTool*> candidates;
  std::optional<std::string_view> single_ns;
  bool multi_ns = false;
  for (const auto& entry : impl.selection.Catalog()) {
    if (wanted && McpToolOwner(*entry) != *wanted) continue;
    if (!impl.selection.Searchable(*entry)) continue;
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
    return detail::OkOutcome(request, "No matching tools found.",
                             ToolEffect::kDefinitelyNoEffect);
  }

  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("tools");
  std::vector<std::string> names;
  for (const auto& m : matches) {
    const auto it = by_name.find(m.name);
    if (it == by_name.end() || it->second == nullptr) continue;
    const DynamicTool& dyn = *it->second;
    w.BeginObject();
    w.Field("name", dyn.schema.name);
    auto summary = detail::FirstLine(dyn.schema.description);
    if (summary.size() > 240) {
      summary.resize(pike::utf8::SafeCutHead(summary, 237));
      summary += "...";
    }
    w.Field("description", summary);
    names.push_back(dyn.schema.name);
    w.EndObject();
  }
  w.EndArray();
  impl.selection.Activate(names);
  w.Field("usage",
          impl.selection.ScriptOnlyMode()
              ? "Call these tools from codemode scripts."
              : "These tools are available directly on the next model turn.");
  w.EndObject();
  std::string body = w.Finish();
  ToolOutcome out =
      detail::OkOutcome(request, body, ToolEffect::kDefinitelyNoEffect);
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
    return detail::FailOutcome(req, std::move(res.error()), {},
                               ToolEffect::kNotStarted);
  }
  const bash_kernel::BashOutcome& outcome = *res;
  auto fail = [&](std::string message,
                  pike::ErrorCode code = pike::ErrorCode::kToolExecutionFailed,
                  ToolEffect effect = ToolEffect::kUnknown) {
    if (outcome.incomplete_output) {
      message += '\n';
      message += bash_kernel::kIncompleteOutput;
    }
    return detail::FailOutcome(req, pike::MakeError(code, std::move(message)),
                               {}, effect);
  };
  auto serialize_resolved = [&](int exit_code, std::string_view stop_name) {
    NestedBashResultWire wire{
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
    if (outcome.incomplete_output) {
      if (!wire.output.empty() && wire.output.back() != '\n')
        wire.output += '\n';
      wire.output += bash_kernel::kIncompleteOutput;
    }
    const ToolEffect eff =
        exit_code == 0 ? ToolEffect::kTookEffect : ToolEffect::kUnknown;
    std::string json = pike::json::ToJsonString(wire);
    if (json.empty()) {
      return fail("bash: failed to serialize script result",
                  pike::ErrorCode::kToolExecutionFailed, eff);
    }
    ToolOutcome out = detail::OkOutcome(req, {}, eff);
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
          return fail(std::move(msg), pike::ErrorCode::kToolExecutionFailed,
                      ToolEffect::kUnknown);
        } else if constexpr (std::same_as<T, bash_kernel::Unknown>) {
          return fail(std::string{bash_kernel::kUnknownResult});
        } else if constexpr (std::same_as<T, bash_kernel::Aborted>) {
          return fail("Command aborted", pike::ErrorCode::kCancelled,
                      ToolEffect::kUnknown);
        } else if constexpr (std::same_as<T, bash_kernel::SpawnFailed>) {
          return fail(
              s.detail.empty() ? std::string{"bash: failed to spawn subprocess"}
                               : s.detail,
              pike::ErrorCode::kToolExecutionFailed, ToolEffect::kNotStarted);
        } else if constexpr (std::same_as<T, bash_kernel::Signaled>) {
          return fail(bash_kernel::SignalDescription(s),
                      pike::ErrorCode::kToolExecutionFailed,
                      ToolEffect::kUnknown);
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

detail::CallRoute RouteFor(const detail::ValidatedCall& call,
                           detail::ResultFor result_for) {
  if (result_for == detail::ResultFor::kScript)
    return detail::CallRoute::kScript;
  return call.is_unwrapped_tool_call ? detail::CallRoute::kToolCall
                                     : detail::CallRoute::kDirect;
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
  for (const auto& dyn : impl.selection.Catalog()) {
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
                done(pike::Fail(pike::ErrorCode::kCancelled,
                                "Operation aborted"));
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

// Runs an authorized tool body, then `post_tool_use` Lifecycle Hooks (before
// `TakeScriptJson` packing and before nested hook contexts are drained onto
// `outcome.content` by `ExecuteCall`), refreshes deferred write File Identity
// snapshots, and packs `script_json` from the post-hook outcome.
template <typename ImplT>
pike::Task<detail::CallResult> RunBodyAndPostToolHooks(
    pike::WeakHandle<ImplT> owner, detail::ValidatedCall call,
    detail::CallContext ctx, pike::CancelToken token,
    hook_blocks::HookTextBatch* hook_batch) {
  const bool for_script = ctx.result_for == detail::ResultFor::kScript;
  const bool has_output_schema = HasOutputSchema(call);
  const auto route = RouteFor(call, ctx.result_for);
  std::vector<std::string> deferred_observed{};
  ToolOutcome outcome =
      co_await ImplT::RunToolBody(owner, call, ctx, token, &deferred_observed);
  outcome = co_await ImplT::RunPostToolUseHooks(
      owner, call, ctx, route, std::move(outcome), token, hook_batch);
  // Write-tool File Identity snapshots refresh after `post_tool_use` (owner
  // liveness re-checked after the hook suspension) so in-place formatters
  // never trigger false external-modification rejections on later edits.
  if (ImplT* cur = owner.Get(); cur != nullptr) {
    for (const std::string& path : deferred_observed) {
      cur->RecordObservedFile(path);
    }
  }
  std::optional<std::string> script_json;
  if (for_script) {
    script_json = TakeScriptJson(call, has_output_schema, outcome);
  }
  co_return detail::CallResult{.outcome = std::move(outcome),
                               .script_json = std::move(script_json)};
}

// Atomic replacement of workspace files is the cancellation boundary (L3b
// Q70, L6 Q78): the worker checks cancellation before `rename` and cleans up
// its staged file, and the reactor never abandons the pool job on cancel.
// Only a filesystem stuck past the bounded settle window yields `unknown`.
constexpr EventLoop::Milliseconds kPublicationSettleTimeout{2000};
constexpr std::string_view kWriteUnsettledMessage =
    "file replacement did not settle within the cancellation wait bound; "
    "outcome is unknown and the write may have taken effect";

[[nodiscard]] ToolOutcome UnsettledPublicationOutcome(
    const ToolCallRequest& req, pike::Error err, std::string_view timeout_msg) {
  if (err.code == pike::ErrorCode::kTimeout) {
    return detail::FailOutcome(
        req,
        pike::MakeError(pike::ErrorCode::kTimeout, std::string{timeout_msg}),
        {}, ToolEffect::kUnknown);
  }
  if (err.code == pike::ErrorCode::kCancelled) {
    return detail::CancelledOutcome(req, ToolEffect::kDefinitelyNoEffect);
  }
  // Submission rejected before the job ran: no effect, but preserve the
  // non-cancellation error code and message.
  return detail::FailOutcome(req, std::move(err), {},
                             ToolEffect::kDefinitelyNoEffect);
}

template <typename WorkFn>
pike::Task<ToolOutcome> RunPublicationOffloaded(pike::OffloadPool* pool,
                                                ToolCallRequest req,
                                                pike::CancelToken token,
                                                WorkFn work,
                                                std::string_view timeout_msg) {
  if (pool == nullptr) {
    co_return work();
  }
  auto wrapped = [w = std::move(work)]() -> pike::Result<ToolOutcome> {
    return w();
  };
  pike::Result<ToolOutcome> res = co_await pool->RunSettled(
      std::move(wrapped), token, kPublicationSettleTimeout);
  if (!res.has_value()) {
    co_return UnsettledPublicationOutcome(req, std::move(res.error()),
                                          timeout_msg);
  }
  co_return std::move(*res);
}

// Runs an authorized `read_many` / `edit_many` off-thread and records the
// identity of every file it read or wrote.
template <typename ImplT, typename WorkFn>
pike::Task<ToolOutcome> RunMultiFileWork(
    pike::WeakHandle<ImplT> owner, pike::OffloadPool* pool, ToolCallRequest req,
    pike::CancelToken token, WorkFn work, bool is_read_only,
    std::vector<std::string>* deferred_observed = nullptr) {
  pike::Result<detail::MultiFileOutcome> done{};
  if (is_read_only) {
    done = pool == nullptr
               ? work()
               : co_await pool->Run(std::move(work), std::move(token));
  } else {
    done = pool == nullptr
               ? work()
               : co_await pool->RunSettled(std::move(work), token,
                                           kPublicationSettleTimeout);
  }
  if (!done.has_value()) {
    if (!is_read_only) {
      co_return UnsettledPublicationOutcome(
          req, std::move(done.error()),
          "file publication did not settle within the cancellation wait "
          "bound; outcome is unknown and files may have been written");
    }
    co_return detail::UnwrapOffloadedOutcome(
        req, std::unexpected(std::move(done.error())),
        ToolEffect::kDefinitelyNoEffect);
  }
  if (deferred_observed != nullptr) {
    *deferred_observed = std::move(done->observed_paths);
  } else if (auto* cur = owner.Get(); cur != nullptr) {
    for (const std::string& path : done->observed_paths) {
      cur->RecordObservedFile(path);
    }
  }
  ToolOutcome out = std::move(done->outcome);
  if (is_read_only) {
    out.effect = ToolEffect::kDefinitelyNoEffect;
  }
  co_return out;
}

template <typename ImplT>
void RecordOrDeferWrittenFile(pike::WeakHandle<ImplT> owner,
                              const std::string& path, bool success,
                              std::vector<std::string>* deferred) {
  if (!success) return;
  if (deferred != nullptr) {
    deferred->push_back(path);
    return;
  }
  if (ImplT* cur = owner.Get(); cur != nullptr) {
    cur->RecordObservedFile(path);
  }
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
    const DynamicTool* dynamic, detail::CallRoute route,
    const detail::ValidatedArgs* args) const {
  if (spec == nullptr && dynamic == nullptr) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "unknown tool '" + std::string{name} + "'");
  }
  if (spec != nullptr && !spec->script_only_parent.empty()) {
    if (selection.Excluded(name))
      return Fail(
          ErrorCode::kToolValidationFailed,
          "tool '" + std::string{name} + "' is excluded by tool selection");
    const auto check = [&](std::string_view operation) {
      return CheckToolCallable(operation, detail::FindTool(operation), nullptr,
                               route);
    };
    if (spec->kind != detail::ToolKind::kEditMany)
      return check(spec->script_only_parent);
    // Discovery can offer edit_many for either operation. A prepared call
    // requires every operation it actually uses, including after approval.
    if (!args) {
      auto edit = check("edit");
      return edit ? edit : check("write");
    }
    const auto* edits = std::get_if<detail::EditManyArgs>(args);
    if (!edits)
      return Fail(ErrorCode::kInternal, "missing edit_many arguments");
    for (const auto& file : edits->files) {
      if (auto status = check(file.Operation()); !status) {
        status.error().message = "edit_many: files[] requires " +
                                 std::string{file.Operation()} + ": " +
                                 status.error().message;
        return status;
      }
    }
    return Ok();
  }
  const ToolExposure exposure =
      spec != nullptr ? spec->exposure : dynamic->exposure;
  return selection.Check(name, exposure, route);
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
        .outcome = detail::FailOutcome(request, std::move(error), {},
                                       ToolEffect::kNotStarted)});
  };
  auto fail_arguments = [&](pike::Error error, std::string_view schema) {
    return std::unexpected(detail::PrepareFailure{
        .outcome = detail::FailOutcome(
            request, std::move(error),
            schema.empty() ? std::string{}
                           : "Expected inputSchema:\n" + std::string{schema},
            ToolEffect::kNotStarted),
        .invalid_arguments = true,
    });
  };
  const detail::ToolSpec* spec = for_script
                                     ? detail::FindScriptTool(request.name)
                                     : FindBuiltin(request.name);
  auto dynamic = spec == nullptr ? selection.Pin(request.name) : nullptr;
  if (pike::Status callable =
          CheckToolCallable(request.name, spec, dynamic.get(), route);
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
  if (spec->kind == detail::ToolKind::kEditMany) {
    auto status = CheckToolCallable(request.name, spec, nullptr, route, &*args);
    if (!status) return fail(std::move(status.error()));
  }
  return detail::ValidatedCall{.request = std::move(request),
                               .spec = spec,
                               .args = std::move(*args),
                               .read_only = spec->read_only};
}

std::expected<detail::ValidatedCall, detail::PrepareFailure>
ToolPipeline::Impl::PrepareCall(const ToolCallRequest& request,
                                detail::ResultFor result_for,
                                bool declared) const {
  auto fail = [&](pike::Error error) {
    return std::unexpected(detail::PrepareFailure{
        .outcome = detail::FailOutcome(request, std::move(error), {},
                                       ToolEffect::kNotStarted)});
  };
  if (config_error.has_value()) return fail(*config_error);
  if (result_for == detail::ResultFor::kScript) {
    return PrepareTarget(request, detail::CallRoute::kScript);
  }
  if (!declared) {
    auto status = CheckToolCallable(request.name, FindBuiltin(request.name),
                                    FindDynamic(request.name),
                                    detail::CallRoute::kDirect);
    if (!status) return fail(std::move(status.error()));
    return fail(MakeError(
        ErrorCode::kToolValidationFailed,
        "tool '" + request.name + "' was not declared in this request"));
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
  std::string name = request.name;
  if (result_for == detail::ResultFor::kModel && name == "tool_call") {
    const auto args =
        detail::ValidateBuiltinArguments(detail::ToolKind::kToolCall, request);
    if (!args.has_value()) return std::nullopt;
    name = std::get<detail::ToolCallArgs>(*args).name;
  }
  if (!name.starts_with("mcp__") || !selection.Registered(name))
    return std::nullopt;
  const auto weak = lifetime.Weak();
  const auto provider = pending_namespaces_provider;
  const auto connecting = provider();
  const auto* current = weak.Get();
  if (!current || connecting.empty()) return std::nullopt;
  const auto wanted = ResolveMcpNamespace(name, current->selection, connecting);
  if (!wanted) return std::nullopt;
  const auto it = std::ranges::find(connecting, *wanted);
  if (it == connecting.end()) return std::nullopt;
  return *it;
}

pike::Task<std::expected<detail::ValidatedCall, detail::PrepareFailure>>
ToolPipeline::Impl::PrepareCallWhenReady(pike::WeakHandle<Impl> owner,
                                         ToolCallRequest request,
                                         detail::ResultFor result_for,
                                         pike::CancelToken token,
                                         bool declared) {
  const Impl* impl = owner.Get();
  if (impl != nullptr && !token.IsCancelled()) {
    const auto connecting = impl->FindConnectingNamespace(request, result_for);
    impl = owner.Get();
    if (connecting && impl && !token.IsCancelled() &&
        impl->namespace_ready_waiter) {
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
        detail::PrepareFailure{.outcome = NotStartedCancelledOutcome(request)});
  }
  co_return impl->PrepareCall(request, result_for, declared);
}

pike::Status ToolPipeline::Impl::ResolveCallTargets(
    detail::ValidatedCall& call) const {
  if (call.spec == nullptr) {
    // An MCP server may have replaced its tools since the call was prepared.
    return call.dynamic && call.dynamic.get() == FindDynamic(call.request.name)
               ? pike::Ok()
               : pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "tool '" + call.request.name +
                                "' changed or is no longer available");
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
      PIKE_ASSIGN_OR_RETURN(call.approved_target, detail::InspectWriteTarget(
                                                      call.resolved_path, raw));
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
        PIKE_ASSIGN_OR_RETURN(auto target, detail::InspectWriteTarget(
                                               call.resolved_path, entry.path));
        call.edit_many_targets.push_back(std::move(target));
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
                                         OperatorWaitObserver on_wait_changed) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                         .message = "Operation aborted"};
  }
  const detail::PolicyEvaluation eval =
      detail::EvaluateToolApprovalRequestDetailed(
          impl->execution_policy, impl->session_grants, request);
  PolicyDisposition effective = eval.disposition;
  if (request.hook_forced) {
    const PolicyDisposition policy_only = detail::EvaluateToolApprovalRequest(
        impl->execution_policy, std::span<const SessionGrant>{}, request);
    if (policy_only == PolicyDisposition::kAllow) {
      request.proposed_session_grants.clear();
    }
    effective = policy_only == PolicyDisposition::kDeny
                    ? PolicyDisposition::kDeny
                    : PolicyDisposition::kAsk;
  }
  if (effective == PolicyDisposition::kAllow) {
    co_return GateResult{.kind = GateOutcomeKind::kAllow};
  }
  if (effective == PolicyDisposition::kDeny) {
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
    OperatorWaitObserver observer;
    bool notified{false};
    explicit WaitGuard(OperatorWaitObserver obs) : observer(std::move(obs)) {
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

namespace {

template <typename ImplT>
void RecordObservedFileIf(pike::WeakHandle<ImplT> owner,
                          const std::string& path, bool success) {
  if (!success) return;
  if (ImplT* cur = owner.Get(); cur != nullptr) cur->RecordObservedFile(path);
}

template <typename ImplT>
pike::Task<ToolOutcome> RunToolSearchBody(pike::WeakHandle<ImplT> owner,
                                          const detail::ValidatedCall& call,
                                          pike::CancelToken token) {
  ImplT* impl = owner.Get();
  if (impl == nullptr) co_return NotStartedCancelledOutcome(call.request);
  const auto& args = std::get<detail::ToolSearchArgs>(call.args);
  std::vector<std::string> pending;
  if (impl->pending_namespaces_provider && impl->namespace_ready_waiter) {
    const auto provider = impl->pending_namespaces_provider;
    pending = provider();
    impl = owner.Get();
    if (impl == nullptr || token.IsCancelled()) {
      co_return NotStartedCancelledOutcome(call.request);
    }
  }
  // Resource helpers have shared names and can arrive from any visible server.
  if (!impl->selection.MaySelectMcpResources()) {
    std::erase_if(pending, [&](const auto& ns) {
      return !impl->selection.MaySelectMcpNamespace(ns);
    });
  }
  const auto wanted =
      ResolveMcpNamespace(TrimAscii(args.query), impl->selection, pending);
  for (const auto& ns : pending) {
    if (wanted && *wanted != ns) continue;
    if (!impl->namespace_ready_waiter) break;
    (void)co_await pike::AwaitAsyncOp<bool>(
        [waiter = impl->namespace_ready_waiter,
         ns](std::move_only_function<void(bool)> done) {
          return waiter(ns, std::move(done));
        },
        []() { return false; }, token);
    impl = owner.Get();
    if (impl == nullptr || token.IsCancelled()) {
      co_return NotStartedCancelledOutcome(call.request);
    }
  }
  co_return ExecuteToolSearch(*impl, call.request, args, wanted);
}

pike::Task<ToolOutcome> RunDynamicToolCall(const detail::ValidatedCall& call,
                                           const detail::CallContext& ctx,
                                           pike::CancelToken token) {
  const auto* dyn = call.dynamic.get();
  const bool is_mcp_tool = dyn->mcp_server.has_value();
  const bool is_read_only = dyn->read_only;
  auto start_fn = dyn->start;
  const ToolCallRequest req = call.request;
  const std::shared_ptr<void> watch =
      ctx.on_operator_wait && dyn->watch_operator_wait
          ? dyn->watch_operator_wait(req, ctx.on_operator_wait)
          : nullptr;
  (void)watch;
  co_return co_await AwaitAsyncTool(
      req,
      [start_fn = std::move(start_fn), req, is_mcp_tool,
       is_read_only](SingleToolCallback done) mutable -> pike::AsyncOp {
        return start_fn(req, [req, is_mcp_tool, is_read_only,
                              done = std::move(done)](
                                 pike::Result<DynamicToolResult> res) mutable {
          if (done) {
            done(DynamicResultToOutcome(req, res, is_mcp_tool, is_read_only));
          }
        });
      },
      std::move(token), pike::AsyncCancelMode::kImmediate,
      ToolEffect::kUnknown);
}

}  // namespace

pike::Task<ToolOutcome> ToolPipeline::Impl::RunToolBody(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const detail::CallContext& ctx, pike::CancelToken token,
    std::vector<std::string>* deferred_observed) {
  const bool for_script = ctx.result_for == detail::ResultFor::kScript;
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return NotStartedCancelledOutcome(call.request);
  }
  const auto route = RouteFor(call, ctx.result_for);
  if (call.dynamic &&
      call.dynamic.get() != impl->FindDynamic(call.request.name)) {
    co_return detail::FailOutcome(
        call.request,
        MakeError(ErrorCode::kToolValidationFailed,
                  "tool '" + call.request.name +
                      "' changed during approval; retry the call"),
        {}, ToolEffect::kNotStarted);
  }
  if (auto status = impl->CheckToolCallable(
          call.request.name, call.spec, call.dynamic.get(), route, &call.args);
      !status) {
    co_return detail::FailOutcome(call.request, std::move(status.error()), {},
                                  ToolEffect::kNotStarted);
  }
  if (call.dynamic) {
    co_return co_await RunDynamicToolCall(call, ctx, std::move(token));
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
          },
          ToolEffect::kDefinitelyNoEffect);
      out.effect = ToolEffect::kDefinitelyNoEffect;
      RecordObservedFileIf(owner, call.resolved_path, out.success);
      co_return out;
    }
    case detail::ToolKind::kLs: {
      ToolOutcome out = co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, resolved = call.resolved_path,
           limit = std::get<detail::LsParams>(call.args).limit]()
              -> pike::Result<ToolOutcome> {
            auto ls_res = detail::ExecuteLs(resolved, limit);
            return ls_res.has_value()
                       ? detail::OkOutcome(req, std::move(*ls_res),
                                           ToolEffect::kDefinitelyNoEffect)
                       : detail::FailOutcome(req, std::move(ls_res.error()), {},
                                             ToolEffect::kDefinitelyNoEffect);
          },
          ToolEffect::kDefinitelyNoEffect);
      out.effect = ToolEffect::kDefinitelyNoEffect;
      co_return out;
    }
    case detail::ToolKind::kWrite: {
      const auto& write_args = std::get<detail::WriteArgs>(call.args);
      if (const pike::Status stale = impl->CheckExternalModification(
              call.resolved_path, write_args.path, "overwriting");
          !stale.has_value()) {
        co_return detail::FailOutcome(call.request, stale.error(), {},
                                      ToolEffect::kNotStarted);
      }
      ToolOutcome out = co_await RunPublicationOffloaded(
          pool, call.request, token,
          [req = call.request, args = write_args, target = call.approved_target,
           token]() { return detail::ExecuteWrite(req, args, target, token); },
          kWriteUnsettledMessage);
      RecordOrDeferWrittenFile(owner, call.resolved_path, out.success,
                               deferred_observed);
      co_return out;
    }
    case detail::ToolKind::kEdit: {
      const auto& edit_args = std::get<detail::EditArgs>(call.args);
      if (const pike::Status stale = impl->CheckExternalModification(
              call.resolved_path, edit_args.path, "editing");
          !stale.has_value()) {
        co_return detail::FailOutcome(call.request, stale.error(), {},
                                      ToolEffect::kNotStarted);
      }
      ToolOutcome out = co_await RunPublicationOffloaded(
          pool, call.request, token,
          [req = call.request, args = edit_args, target = call.approved_target,
           max_read = impl->config.max_read_bytes, token]() {
            return detail::ExecuteEdit(req, args, target, max_read, token);
          },
          kWriteUnsettledMessage);
      RecordOrDeferWrittenFile(owner, call.resolved_path, out.success,
                               deferred_observed);
      co_return out;
    }
    case detail::ToolKind::kToolSearch:
      co_return co_await RunToolSearchBody(owner, call, token);
    case detail::ToolKind::kToolCall:
      co_return detail::FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kInternal,
                          "tool_call must be unwrapped during validation"),
          {}, ToolEffect::kNotStarted);
    case detail::ToolKind::kCodemode:
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [&call, parent_id = call.request.id, bash_env = ctx.bash_env,
           initial_store = ctx.codemode_store != nullptr
                               ? *ctx.codemode_store
                               : std::map<std::string, std::string>{}](
              Impl& cur, SingleToolCallback done) mutable -> pike::AsyncOp {
            const auto weak = cur.lifetime.Weak();
            auto host = cur.BuildCodemodeHost(parent_id, bash_env,
                                              std::move(initial_store));
            if (!weak.Alive()) {
              done(NotStartedCancelledOutcome(call.request));
              return {};
            }
            return cur.codemode_executor.StartScript(
                call.request, std::get<detail::CodemodeArgs>(call.args),
                bash_env.session_id, std::move(host), std::move(done));
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle,
          ToolEffect::kUnknown);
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
                done(detail::OkOutcome(req, std::move(*res),
                                       ToolEffect::kDefinitelyNoEffect));
              } else if (res.error().code == pike::ErrorCode::kCancelled) {
                done(CancelledOutcome(req, ToolEffect::kDefinitelyNoEffect));
              } else {
                done(detail::FailOutcome(req, std::move(res.error()), {},
                                         ToolEffect::kDefinitelyNoEffect));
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
          std::move(token), pike::AsyncCancelMode::kImmediate,
          ToolEffect::kDefinitelyNoEffect);
      outcome.effect = ToolEffect::kDefinitelyNoEffect;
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
          std::move(token), pike::AsyncCancelMode::kGracefulSettle,
          ToolEffect::kUnknown);
    case detail::ToolKind::kReadMany:
      co_return co_await RunMultiFileWork(
          std::move(owner), pool, call.request, token,
          [req = call.request, args = std::get<detail::ReadManyArgs>(call.args),
           paths = call.read_many_paths,
           stop = token]() -> pike::Result<detail::MultiFileOutcome> {
            return detail::ExecuteReadMany(req, args, paths, stop);
          },
          /*is_read_only=*/true);
    case detail::ToolKind::kEditMany: {
      const auto& args = std::get<detail::EditManyArgs>(call.args);
      for (std::size_t i = 0U; i < call.edit_many_targets.size(); ++i) {
        const detail::EditManyFileEntry& entry = args.files[i];
        if (pike::Status stale = impl->CheckExternalModification(
                call.edit_many_targets[i].resolved_path, entry.path,
                entry.content.has_value() ? "overwriting" : "editing");
            !stale.has_value()) {
          co_return detail::FailOutcome(call.request, std::move(stale.error()));
        }
      }
      co_return co_await RunMultiFileWork(
          std::move(owner), pool, call.request, token,
          [req = call.request, args, targets = call.edit_many_targets,
           max_read = impl->config.max_read_bytes,
           token]() -> pike::Result<detail::MultiFileOutcome> {
            return detail::ExecuteEditMany(req, args, targets, max_read, token);
          },
          /*is_read_only=*/false, deferred_observed);
    }
  }
  co_return detail::FailOutcome(
      call.request,
      pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"), {},
      ToolEffect::kNotStarted);
}

struct CallHookState {
  bool arguments_rewritten{false};
  bool nested_script{false};
  hook_blocks::HookTextBatch batch{};
  std::string pre_context_raw{};
  std::string pre_hook_label{};
  HookOutputSpillContext spill{};

  detail::CallResult Finish(ToolOutcome out,
                            const detail::ValidatedCall& call) {
    if ((arguments_rewritten || call.is_unwrapped_tool_call) &&
        !out.resolved_arguments_json.has_value()) {
      out.resolved_arguments_json = call.request.arguments;
    }
    detail::CallResult res{.outcome = std::move(out)};
    if (nested_script) return res;
    if (!pre_context_raw.empty()) {
      batch.AddSegment(std::move(pre_context_raw), std::move(pre_hook_label));
    }
    if (!batch.Empty()) batch.Apply(res.outcome, spill);
    return res;
  }
};

pike::Task<detail::CallResult> ToolPipeline::Impl::ExecuteCall(
    pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
    detail::CallContext ctx, pike::CancelToken token) {
  const bool for_script = ctx.result_for == detail::ResultFor::kScript;
  CallHookState hooks{};
  hooks.nested_script = for_script && !ctx.parent_call_id.empty();
  hooks.spill.session_id = ctx.bash_env.session_id;
  auto finish = [&](ToolOutcome out) {
    return hooks.Finish(std::move(out), call);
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
    co_return finish(NotStartedCancelledOutcome(call.request));
  }
  hooks.spill.artifacts_dir = impl->config.artifacts_dir;
  hooks.spill.cwd = impl->config.workspace_root;
  const auto route = RouteFor(call, ctx.result_for);
  // A queued call has not been approved yet. Revalidate a refreshed definition
  // before authorization, without upgrading a concurrent read to a write.
  if (call.dynamic &&
      impl->FindDynamic(call.request.name) != call.dynamic.get()) {
    auto fresh = impl->PrepareTarget(call.request, route);
    if (!fresh) co_return finish(std::move(fresh.error().outcome));
    if (call.read_only && !fresh->read_only)
      co_return finish(detail::FailOutcome(
          call.request,
          MakeError(ErrorCode::kToolValidationFailed,
                    "tool is no longer read-only; retry the call"),
          {}, ToolEffect::kNotStarted));
    fresh->is_unwrapped_tool_call = call.is_unwrapped_tool_call;
    call = std::move(*fresh);
  } else if (auto status =
                 impl->CheckToolCallable(call.request.name, call.spec,
                                         call.dynamic.get(), route, &call.args);
             !status) {
    co_return finish(detail::FailOutcome(
        call.request, std::move(status.error()), {}, ToolEffect::kNotStarted));
  }
  if (pike::Status resolved = impl->ResolveCallTargets(call);
      !resolved.has_value()) {
    co_return finish(detail::FailOutcome(call.request,
                                         std::move(resolved.error()), {},
                                         ToolEffect::kNotStarted));
  }
  if (ctx.skip_unstarted.IsCancelled()) {
    co_return finish(detail::SkippedAfterDeclineOutcome(call.request));
  }

  // `pre_tool_use` Lifecycle Hooks run after target resolution on the
  // unwrapped real tool name and before Tool Approval. Pre-execution hook
  // denials return before `kStarted` (no tool body started, no batch skip).
  PreToolHookGate hook_gate{};
  hook_gate.approval_request = detail::BuildApprovalRequestForCall(
      call, impl->canonical_roots, for_script, ctx.parent_call_id);
  if (impl->hooks_config != nullptr &&
      !impl->hooks_config->pre_tool_use.empty()) {
    hook_gate = co_await RunPreToolUseHooks(
        owner, call, ctx, route, std::move(hook_gate.approval_request), token);
    impl = owner.Get();
    if (impl == nullptr || token.IsCancelled()) {
      co_return finish(NotStartedCancelledOutcome(call.request));
    }
    if (hook_gate.arguments_rewritten) {
      call = std::move(hook_gate.call);
      hooks.arguments_rewritten = true;
    }
    hooks.pre_context_raw = std::move(hook_gate.additional_context_raw);
    hooks.pre_hook_label = std::move(hook_gate.hook_label);
    if (hooks.nested_script && !hooks.pre_context_raw.empty()) {
      impl->StoreNestedHookContext(ctx.parent_call_id, call.request.id,
                                   /*is_post_tool=*/false,
                                   std::move(hooks.pre_context_raw),
                                   std::move(hooks.pre_hook_label));
    }
    if (hook_gate.early_outcome.has_value()) {
      ToolOutcome early = std::move(*hook_gate.early_outcome);
      if (!hooks.nested_script && !hook_gate.denial_text.empty()) {
        // Failure text is rendered as `Error[code]: <message>` then `\n` plus
        // any appended context block; count both against the Hook text budget.
        hooks.batch.SetReplacement(hook_gate.denial_text, "\n");
      }
      co_return finish(std::move(early));
    }
  }

  notify(ExecutionPhase::kStarted);
  impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    notify(ExecutionPhase::kFinished);
    co_return finish(NotStartedCancelledOutcome(call.request));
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
  GateResult gate{};
  if (hook_gate.hook_allowed) {
    gate.kind = GateOutcomeKind::kAllow;
  } else {
    gate = co_await GateAndAuthorizeCall(
        owner, std::move(hook_gate.approval_request), gate_cancel.Token(),
        ctx.on_operator_wait);
  }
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
        outcome = NotStartedCancelledOutcome(call.request);
      } else {
        detail::CallResult body_res = co_await RunBodyAndPostToolHooks(
            owner, call, ctx, token,
            hooks.nested_script ? nullptr : &hooks.batch);
        outcome = std::move(body_res.outcome);
        script_json = std::move(body_res.script_json);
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
  if (Impl* cur = owner.Get(); cur != nullptr) {
    auto items = cur->TakeNestedHookContexts(call.request.id);
    if (!hooks.nested_script) {
      for (auto& item : items) {
        hooks.batch.AddSegment(std::move(item.raw), std::move(item.label));
      }
    }
  }
  notify(ExecutionPhase::kFinished);
  detail::CallResult result = finish(std::move(outcome));
  result.script_json = std::move(script_json);
  result.decline_feedback = std::move(decline_feedback);
  co_return result;
}
}  // namespace pike::tools
