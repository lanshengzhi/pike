#include "pike/agents/ExploreTool.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::agents {
namespace {

struct ParsedExploreArgs {
  std::vector<ExploreTask> tasks{};
  std::optional<std::size_t> max_concurrency{};
  std::size_t max_chars_per_branch{kDefaultExploreSummaryMaxBranchChars};
};

std::string BuildExploreToolSchema(std::size_t max_queries) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "object");
  w.BeginObject("properties");

  w.BeginObject("queries");
  w.Field("type", "array");
  w.Field("minItems", 1);
  w.Field("maxItems", static_cast<std::uint64_t>(max_queries));
  w.BeginObject("items");
  w.Field("type", "object");
  w.BeginObject("properties");
  w.BeginObject("id");
  w.Field("type", "string");
  w.EndObject();
  w.BeginObject("prompt");
  w.Field("type", "string");
  w.Field("minLength", 1);
  w.EndObject();
  w.EndObject();
  w.StrArrayField("required", {"prompt"});
  w.Field("additionalProperties", false);
  w.EndObject();
  w.EndObject();

  w.BeginObject("max_concurrency");
  w.Field("type", "integer");
  w.Field("minimum", 1);
  w.EndObject();

  w.BeginObject("max_chars_per_branch");
  w.Field("type", "integer");
  w.Field("minimum", 0);
  w.EndObject();

  w.EndObject();
  w.StrArrayField("required", {"queries"});
  w.Field("additionalProperties", false);
  w.EndObject();
  return w.Finish();
}

pike::Result<std::uint64_t> ParseNonNegativeInt(pike::json::View view,
                                                std::string_view field_name) {
  if (const auto signed_val = view.AsInt64(); signed_val.has_value()) {
    if (*signed_val < 0) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "explore_parallel '" + std::string{field_name} + "' must be >= 0");
    }
    return static_cast<std::uint64_t>(*signed_val);
  }
  if (const auto unsigned_val = view.AsUint64(); unsigned_val.has_value()) {
    return *unsigned_val;
  }
  return pike::Fail(
      pike::ErrorCode::kInvalidArgument,
      "explore_parallel '" + std::string{field_name} + "' must be an integer");
}

pike::Result<ParsedExploreArgs> ParseExploreArgs(
    std::string_view raw_arguments, const ExploreToolConfig& config) {
  const std::string_view args_text = pike::TrimAscii(raw_arguments).empty()
                                         ? std::string_view{"{}"}
                                         : raw_arguments;
  auto doc = pike::json::ParseDoc(args_text);
  if (!doc.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "explore_parallel arguments are not valid JSON: " +
                          doc.error().message);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "explore_parallel arguments must be a JSON object");
  }
  static constexpr std::array<std::string_view, 3> kAllowedTopKeys{
      "queries", "max_concurrency", "max_chars_per_branch"};
  PIKE_TRY(root.RejectUnknownKeys(kAllowedTopKeys));

  const pike::json::View queries_view = root.Find("queries");
  if (!queries_view || !queries_view.IsArray()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "explore_parallel requires a 'queries' array");
  }
  if (queries_view.Size() == 0U) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "explore_parallel requires at least one query in 'queries'");
  }
  if (queries_view.Size() > config.max_queries) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "explore_parallel received " +
                          std::to_string(queries_view.Size()) +
                          " queries, exceeding max_queries (" +
                          std::to_string(config.max_queries) + ")");
  }

  ParsedExploreArgs parsed{};
  parsed.max_chars_per_branch = config.max_chars_per_branch;
  parsed.tasks.reserve(queries_view.Size());

  static constexpr std::array<std::string_view, 2> kAllowedQueryKeys{"id",
                                                                     "prompt"};
  std::unordered_set<std::string> seen_ids;
  seen_ids.reserve(queries_view.Size());

  std::size_t idx = 0;
  for (auto it = queries_view.ArrayIter(); it.Next(); ++idx) {
    const pike::json::View entry = it.Value();
    if (!entry.IsObject()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "explore_parallel query at index " +
                            std::to_string(idx) + " must be a JSON object");
    }
    PIKE_TRY(entry.RejectUnknownKeys(kAllowedQueryKeys));

    const pike::json::View prompt_view = entry.Find("prompt");
    const std::optional<std::string_view> prompt_opt = prompt_view.AsString();
    if (!prompt_opt.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "explore_parallel query at index " +
                            std::to_string(idx) +
                            " requires a string 'prompt'");
    }
    const std::string_view prompt_str = *prompt_opt;
    if (!pike::HasNonWhitespace(prompt_str)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "explore_parallel query at index " +
                            std::to_string(idx) +
                            " requires a non-empty 'prompt'");
    }

    std::string id_str;
    if (const pike::json::View id_view = entry.Find("id"); id_view) {
      const std::optional<std::string_view> id_opt = id_view.AsString();
      if (!id_opt.has_value()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "explore_parallel query at index " +
                              std::to_string(idx) + " 'id' must be a string");
      }
      id_str = std::string{*id_opt};
      if (!id_str.empty() && !seen_ids.insert(id_str).second) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "explore_parallel duplicate query id '" + id_str + "'");
      }
    }

    parsed.tasks.push_back(ExploreTask{
        .id = std::move(id_str),
        .prompt = std::string{prompt_str},
    });
  }

  if (const pike::json::View mc = root.Find("max_concurrency"); mc) {
    PIKE_ASSIGN_OR_RETURN(const std::uint64_t val,
                          ParseNonNegativeInt(mc, "max_concurrency"));
    if (val < 1U) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "explore_parallel 'max_concurrency' must be >= 1");
    }
    parsed.max_concurrency = static_cast<std::size_t>(
        std::min<std::uint64_t>(val, std::numeric_limits<std::size_t>::max()));
  }

  if (const pike::json::View mcb = root.Find("max_chars_per_branch"); mcb) {
    PIKE_ASSIGN_OR_RETURN(const std::uint64_t val,
                          ParseNonNegativeInt(mcb, "max_chars_per_branch"));
    parsed.max_chars_per_branch = static_cast<std::size_t>(
        std::min<std::uint64_t>(val, std::numeric_limits<std::size_t>::max()));
  }

  return parsed;
}

struct ExploreInvocationState {
  std::shared_ptr<AgentPool> pool{};
  pike::tools::DynamicTool::CompletionCallback done{};
  bool settled{false};
};

}  // namespace

pike::tools::DynamicTool MakeExploreParallelTool(pike::EventLoop& loop,
                                                 pike::ai::ModelRuntime& models,
                                                 ExploreToolConfig config) {
  std::string schema_json = BuildExploreToolSchema(config.max_queries);
  return pike::tools::DynamicTool{
      .schema =
          {
              .name = "explore_parallel",
              .description =
                  "Run independent read-only exploration queries in parallel "
                  "using bounded sub-agents restricted to read, grep, and "
                  "find. Returns a compact per-branch summary in input order.",
              .parameters_json = std::move(schema_json),
          },
      .exposure = pike::tools::ToolExposure::kDirect,
      .read_only = true,
      .default_active = false,
      .start = [&loop, &models, cfg = std::move(config)](
                   const pike::tools::ToolCallRequest& req,
                   pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        auto parsed = ParseExploreArgs(req.arguments, cfg);
        if (!parsed.has_value()) {
          if (done) {
            done(pike::tools::DynamicToolResult{
                .content = parsed.error().message,
                .is_error = true,
            });
          }
          return {};
        }

        AgentPoolOptions pool_opts = cfg.pool_options;
        if (pool_opts.runtime.shared_model_runtime == nullptr) {
          pool_opts.runtime.shared_model_runtime = &models;
        }
        ExploreOptions explore_opts = cfg.explore_options;
        if (parsed->max_concurrency.has_value()) {
          explore_opts.max_concurrency = *parsed->max_concurrency;
        }
        const std::size_t max_chars_per_branch = parsed->max_chars_per_branch;

        auto state = std::make_shared<ExploreInvocationState>();
        state->pool = std::make_shared<AgentPool>(loop, std::move(pool_opts));
        state->done = std::move(done);

        // AgentPool::StartReadOnlyFanOut drives all branch sessions on `loop`
        // via callbacks without calling EventLoop::RunUntil(), avoiding pump
        // re-entrancy when invoked inside ToolPipeline::ExecuteBatch().
        pike::AsyncOp op = state->pool->StartReadOnlyFanOut(
            std::move(parsed->tasks), std::move(explore_opts),
            [state, max_chars_per_branch](pike::Result<ExploreReport> report) {
              if (state->settled) return;
              state->settled = true;
              auto cb = std::move(state->done);
              auto pool_guard = std::move(state->pool);
              if (!cb) return;
              if (!report.has_value()) {
                if (report.error().code == pike::ErrorCode::kCancelled) {
                  cb(std::unexpected(report.error()));
                } else {
                  cb(pike::tools::DynamicToolResult{
                      .content = report.error().Format(),
                      .is_error = true,
                  });
                }
                return;
              }
              std::string summary =
                  FormatExploreSummary(*report, max_chars_per_branch);
              const bool all_failed = (report->completed_count == 0U);
              cb(pike::tools::DynamicToolResult{
                  .content = std::move(summary),
                  .is_error = all_failed,
              });
            });

        if (state->settled) return {};
        return pike::AsyncOp{
            .op = op.op,
            .cancel =
                [state]() {
                  if (state->settled) return;
                  state->settled = true;
                  state->done = {};
                  auto pool = std::move(state->pool);
                  if (pool) pool->CancelAll();
                },
        };
      },
  };
}

}  // namespace pike::agents
