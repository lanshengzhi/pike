#include "pike/config/Settings.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr std::array<std::string_view, 1> kIgnoredRootKeys = {"$schema"};
constexpr std::array<std::string_view, 3> kAutoBool = {"auto", "true", "false"};
constexpr std::array<std::string_view, 4> kTermImages = {"kitty", "iterm2",
                                                         "auto", "false"};
constexpr std::array<std::string_view, 2> kTuiMode = {"fullscreen", "regular"};
constexpr std::array<std::string_view, 3> kQuietStartup = {"false", "true",
                                                           "header"};
constexpr std::array<std::string_view, 3> kDoubleEsc = {"tree", "fork", "none"};
constexpr std::array<std::string_view, 5> kTreeFilter = {
    "default", "no_tools", "user_only", "labeled_only", "all"};
constexpr std::array<std::string_view, 2> kExitOutput = {"transcript",
                                                         "resume_hint"};
constexpr std::array<std::string_view, 3> kScrollbar = {"auto", "always",
                                                        "hidden"};
constexpr std::array<std::string_view, 3> kCacheRetention = {"short", "long",
                                                             "none"};
constexpr std::array<std::string_view, 3> kCacheScope = {"prefix", "session",
                                                         "off"};
constexpr std::array<std::string_view, 2> kCodemodeMode = {"on", "only"};
constexpr std::array<std::string_view, 2> kMaxTokensField = {
    "max_tokens", "max_completion_tokens"};
constexpr std::array<std::string_view, 6> kThinkingFormat = {
    "openai", "openrouter", "deepseek", "qwen", "zai", "none"};
constexpr std::array<std::string_view, 2> kCacheControlFormat = {"none",
                                                                 "anthropic"};

bool OneOf(std::string_view v, std::span<const std::string_view> set) noexcept {
  return std::ranges::find(set, v) != set.end();
}

template <typename IntT>
pike::Status NonNeg(pike::json::View val, IntT& dst) {
  if (!val.IsNumber()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument, "expected number");
  }
  constexpr auto kMaxU =
      static_cast<std::uint64_t>(std::numeric_limits<IntT>::max());
  if (const auto u = val.AsUint64()) {
    dst =
        *u >= kMaxU ? std::numeric_limits<IntT>::max() : static_cast<IntT>(*u);
  } else if (const auto d = val.AsDouble();
             d && std::isfinite(*d) && *d >= 0.0) {
    constexpr double kMaxD =
        static_cast<double>(std::numeric_limits<IntT>::max());
    dst =
        *d >= kMaxD ? std::numeric_limits<IntT>::max() : static_cast<IntT>(*d);
  }
  return pike::Ok();
}

template <const auto& kSet, bool kBool = false, typename DstT = std::string>
pike::Status Enum(pike::json::View val, DstT& dst) {
  std::optional<std::string_view> sv;
  if constexpr (kBool) {
    if (const auto b = val.AsBool()) {
      sv = *b ? std::string_view{"true"} : std::string_view{"false"};
    }
  }
  if (!sv) {
    sv = val.AsString();
  }
  if (!sv) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      kBool ? "expected boolean or string" : "expected string");
  }
  if (OneOf(*sv, kSet)) {
    dst = std::string{*sv};
  }
  return pike::Ok();
}

template <typename E, std::optional<E> (*ParseFn)(std::string_view)>
pike::Status TypedEnum(pike::json::View val, E& dst) {
  const auto s = val.AsString();
  if (!s) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument, "expected string");
  }
  if (const auto parsed = ParseFn(*s)) {
    dst = *parsed;
  }
  return pike::Ok();
}

pike::Status WheelLines(pike::json::View val, std::string& dst) {
  if (const auto s = val.AsString()) {
    if (*s == "auto") dst = "auto";
    return pike::Ok();
  }
  if (const auto num = val.AsDouble()) {
    if (std::isfinite(*num)) {
      dst = std::to_string(static_cast<int>(std::clamp(*num, 1.0, 100.0)));
    }
    return pike::Ok();
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "expected number or string");
}

pike::Status CodemodeModeValue(pike::json::View val, std::string& dst) {
  const auto s = val.AsString();
  if (!s || !OneOf(*s, kCodemodeMode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected 'on' or 'only'");
  }
  dst = std::string{*s};
  return pike::Ok();
}

pike::Status NonNegInt(pike::json::View val, std::size_t& dst) {
  const auto u = val.AsUint64();
  if (!u) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected a non-negative integer");
  }
  constexpr auto kMaxU =
      static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max());
  dst = *u >= kMaxU ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(*u);
  return pike::Ok();
}

// Positive safely representable millisecond count (L4 Q198): fits int64 ms
// (and int64 ns when converted via EventLoop::DeadlineAfter, which also
// saturates Now() + delay without signed overflow). Assigns dst only on
// success so a rejected override keeps any inherited value unchanged.
pike::Status PositiveMs(pike::json::View val,
                        std::optional<std::uint64_t>& dst) {
  constexpr std::uint64_t kMaxMs =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) /
      1'000'000ULL;
  const auto u = val.IsNumber() ? val.AsUint64() : std::nullopt;
  if (!u || *u == 0 || *u > kMaxMs) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected a positive integer number of milliseconds");
  }
  dst = u;
  return pike::Ok();
}

}  // namespace
}  // namespace pike::config

namespace pike::json {
namespace c = pike::config;
using OptStr = std::optional<std::string>;

template <>
struct JsonValueCodec<c::DefaultProjectTrust> {
  static Status Decode(View v, c::DefaultProjectTrust& out) {
    return c::TypedEnum<c::DefaultProjectTrust, c::ParseDefaultProjectTrust>(
        v, out);
  }
  static void Encode(Writer& w, c::DefaultProjectTrust v) {
    w.Elem(c::DefaultProjectTrustName(v));
  }
};

template <>
struct JsonValueCodec<c::QueueDeliveryMode> {
  static Status Decode(View v, c::QueueDeliveryMode& out) {
    return c::TypedEnum<c::QueueDeliveryMode, c::ParseQueueDeliveryMode>(v,
                                                                         out);
  }
  static void Encode(Writer& w, c::QueueDeliveryMode v) {
    w.Elem(c::QueueDeliveryModeName(v));
  }
};

template <>
struct JsonStruct<c::DeclaredModelPricingConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::DeclaredModelPricingConfig;
    return std::tuple{
        Field("input_per_million", &T::input_per_million),
        Field("output_per_million", &T::output_per_million),
        Field("cache_read_per_million", &T::cache_read_per_million),
        Field("cache_write_per_million", &T::cache_write_per_million),
        Field("cache_write_1h_per_million", &T::cache_write_1h_per_million),
    };
  }
};

template <>
struct JsonStruct<c::DeclaredPromptCacheConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::DeclaredPromptCacheConfig;
    return std::tuple{
        Field("short_ttl_seconds", &T::short_ttl_seconds),
        Field("long_ttl_seconds", &T::long_ttl_seconds),
    };
  }
};

template <>
struct JsonStruct<c::ProviderCompatConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::ProviderCompatConfig;
    constexpr FieldOptions kOmit{.omit_empty = true};
    return std::tuple{
        Field("max_tokens_field", &T::max_tokens_field, kOmit),
        Field("thinking_format", &T::thinking_format, kOmit),
        Field("supports_developer_role", &T::supports_developer_role),
        Field("supports_store", &T::supports_store),
        Field("supports_usage_in_streaming", &T::supports_usage_in_streaming),
        Field("cache_control_format", &T::cache_control_format, kOmit),
        Field("force_adaptive_thinking", &T::force_adaptive_thinking),
        Field("tool_updates", &T::tool_updates, {.omit_empty = true}),
    };
  }
};

template <>
struct JsonStruct<c::ThinkingBudgetsConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::ThinkingBudgetsConfig;
    return std::tuple{
        Field("minimal", &T::minimal),
        Field("low", &T::low),
        Field("medium", &T::medium),
        Field("high", &T::high),
    };
  }
};

template <>
struct JsonStruct<c::DeclaredModelConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::DeclaredModelConfig;
    return std::tuple{
        Field("id", &T::id),
        Field("name", &T::name),
        Field("context_window", &T::context_window),
        Field("max_output_tokens", &T::max_output_tokens),
        Field("input_modalities", &T::input_modalities),
        Field("reasoning_levels", &T::reasoning_levels),
        Field("pricing", &T::pricing),
        Field("prompt_cache", &T::prompt_cache),
        Field("compat", &T::compat),
    };
  }
};

template <>
struct JsonStruct<c::ProviderEndpointConfig> {
  static constexpr auto Fields() noexcept {
    using T = c::ProviderEndpointConfig;
    constexpr FieldOptions kOmit{.omit_empty = true};
    return std::tuple{
        Field("protocol", &T::protocol, kOmit),
        Field("base_url", &T::base_url, kOmit),
        Field("api_key_env", &T::api_key_env, kOmit),
        Field("extra_headers", &T::extra_headers, kOmit),
        Field("prompt_cache_scope", &T::prompt_cache_scope, kOmit),
        Field("compat", &T::compat),
        Field("models", &T::models, kOmit),
    };
  }
};

template <>
struct JsonStruct<c::CompactionModelOverride> {
  static constexpr auto Fields() noexcept {
    using T = c::CompactionModelOverride;
    return std::tuple{Field("reserve_tokens", &T::reserve_tokens),
                      Field("keep_recent_tokens", &T::keep_recent_tokens)};
  }
};

template <>
struct JsonStruct<c::CompactionSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::CompactionSettings;
    return std::tuple{
        Field("enabled", &T::enabled),
        Field("reserve_tokens", &T::reserve_tokens, &c::NonNeg<std::size_t>),
        Field("keep_recent_tokens", &T::keep_recent_tokens,
              &c::NonNeg<std::size_t>),
        Field("model_overrides", &T::model_overrides),
    };
  }
};

template <>
struct JsonStruct<c::BranchSummarySettings> {
  static constexpr auto Fields() noexcept {
    using T = c::BranchSummarySettings;
    return std::tuple{
        Field("reserve_tokens", &T::reserve_tokens, &c::NonNeg<std::size_t>),
        Field("skip_prompt", &T::skip_prompt),
    };
  }
};

template <>
struct JsonStruct<c::GatewaySettings> {
  static constexpr auto Fields() noexcept {
    using T = c::GatewaySettings;
    return std::tuple{
        Field("idle_timeout_ms", &T::idle_timeout_ms, &c::PositiveMs),
        Field("request_timeout_ms", &T::request_timeout_ms, &c::PositiveMs),
    };
  }
};

template <>
struct JsonStruct<c::RetrySettings> {
  static constexpr auto Fields() noexcept {
    using T = c::RetrySettings;
    return std::tuple{
        Field("enabled", &T::enabled),
        Field("max_retries", &T::max_retries, &c::NonNeg<std::uint32_t>),
        Field("base_delay_ms", &T::base_delay_ms, &c::NonNeg<std::uint64_t>),
        Field("max_agent_delay_ms", &T::max_agent_delay_ms,
              &c::NonNeg<std::uint64_t>),
    };
  }
};

template <>
struct JsonStruct<c::CodemodeSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::CodemodeSettings;
    return std::tuple{
        Field("mode", &T::mode, &c::CodemodeModeValue),
        Field("inline_budget", &T::inline_budget, &c::NonNegInt),
    };
  }
};

template <>
struct JsonStruct<c::TerminalSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::TerminalSettings;
    return std::tuple{
        Field("show_images", &T::show_images),
        Field("image_width_cells", &T::image_width_cells,
              &c::NonNeg<std::uint32_t>),
        Field("clear_on_shrink", &T::clear_on_shrink),
        Field("show_terminal_progress", &T::show_terminal_progress),
        Field("hyperlinks", &T::hyperlinks, &c::Enum<c::kAutoBool, 1, OptStr>),
        Field("images", &T::images, &c::Enum<c::kTermImages, 1, OptStr>),
        Field("true_color", &T::true_color, &c::Enum<c::kAutoBool, 1, OptStr>),
    };
  }
};

template <>
struct JsonStruct<c::ImageSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::ImageSettings;
    return std::tuple{Field("auto_resize", &T::auto_resize),
                      Field("block_images", &T::block_images)};
  }
};

template <>
struct JsonStruct<c::MarkdownSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::MarkdownSettings;
    return std::tuple{
        Field("code_block_indent", &T::code_block_indent),
    };
  }
};

template <>
struct JsonStruct<c::TuiSettings> {
  static constexpr auto Fields() noexcept {
    using T = c::TuiSettings;
    return std::tuple{
        Field("default_provider", &T::default_provider),
        Field("model_thinking_levels", &T::model_thinking_levels),
        Field("theme", &T::theme),
        Field("mode", &T::mode, &c::Enum<c::kTuiMode>),
        Field("quiet_startup", &T::quiet_startup,
              &c::Enum<c::kQuietStartup, true>),
        Field("hide_thinking_block", &T::hide_thinking_block),
        Field("external_editor", &T::external_editor),
        Field("double_escape_action", &T::double_escape_action,
              &c::Enum<c::kDoubleEsc>),
        Field("tree_filter_mode", &T::tree_filter_mode,
              &c::Enum<c::kTreeFilter>),
        Field("editor_padding_x", &T::editor_padding_x,
              &c::NonNeg<std::uint32_t>),
        Field("output_pad", &T::output_pad, &c::NonNeg<std::uint32_t>),
        Field("autocomplete_max_visible", &T::autocomplete_max_visible,
              &c::NonNeg<std::uint32_t>),
        Field("show_hardware_cursor", &T::show_hardware_cursor),
        Field("fullscreen_exit_output", &T::fullscreen_exit_output,
              &c::Enum<c::kExitOutput>),
        Field("fullscreen_scrollbar", &T::fullscreen_scrollbar,
              &c::Enum<c::kScrollbar>),
        Field("fullscreen_copy_on_select", &T::fullscreen_copy_on_select),
        Field("fullscreen_wheel_scroll_lines",
              &T::fullscreen_wheel_scroll_lines, &c::WheelLines),
        Field("branch_summary", &T::branch_summary),
        Field("terminal", &T::terminal),
        Field("images", &T::images),
        Field("markdown", &T::markdown),
    };
  }
};

template <>
struct JsonStruct<c::Settings> {
  static constexpr auto Fields() noexcept {
    using T = c::Settings;
    constexpr auto kTrust =
        &c::TypedEnum<c::DefaultProjectTrust, c::ParseDefaultProjectTrust>;
    constexpr auto kQueue =
        &c::TypedEnum<c::QueueDeliveryMode, c::ParseQueueDeliveryMode>;
    return std::tuple{
        Field("default_model", &T::default_model),
        Field("default_thinking", &T::default_thinking),
        Field("thinking_budgets", &T::thinking_budgets),
        Field("cache_retention", &T::cache_retention),
        Field("prompt_cache_scope", &T::prompt_cache_scope),
        Field("default_tools", &T::default_tools),
        Field("enabled_models", &T::enabled_models),
        Field("providers", &T::providers),
        Field("compaction", &T::compaction),
        Field("retry", &T::retry),
        Field("gateway", &T::gateway),
        Field("codemode", &T::codemode),
        Field("tui", &T::tui),
        Field("skill_dirs", &T::skill_dirs),
        Field("prompt_dirs", &T::prompt_dirs),
        Field("theme_dirs", &T::theme_dirs),
        Field("default_project_trust", &T::default_project_trust, kTrust),
        Field("steering_mode", &T::steering_mode, kQueue),
        Field("follow_up_mode", &T::follow_up_mode, kQueue),
        Field("http_proxy", &T::http_proxy),
        Field("shell_path", &T::shell_path),
        Field("shell_command_prefix", &T::shell_command_prefix),
    };
  }
};

}  // namespace pike::json

namespace pike::config {
namespace {

void EmitDiag(std::vector<ResourceDiagnostic>& diags, DiagnosticSeverity sev,
              const std::string& path, std::string message) {
  diags.push_back({.severity = sev,
                   .scope = "config",
                   .path = path,
                   .message = std::move(message)});
}

std::string_view StripFieldPrefix(std::string_view msg,
                                  std::string_view path) noexcept {
  if (!path.empty() && msg.starts_with("field '")) {
    const std::string_view rest = msg.substr(7);
    if (rest.starts_with(path) && rest.substr(path.size()).starts_with("': ")) {
      return rest.substr(path.size() + 3);
    }
  }
  return msg;
}

void SanitizeOptionalEnum(std::optional<std::string>& field,
                          std::span<const std::string_view> allowed,
                          std::string_view key, std::string_view expected_desc,
                          const std::string* path, std::string_view scope_label,
                          std::vector<ResourceDiagnostic>* diags) {
  if (!field) {
    return;
  }
  std::string norm = pike::ToLowerAscii(*field);
  if (OneOf(norm, allowed)) {
    field = std::move(norm);
    return;
  }
  if (diags != nullptr && path != nullptr) {
    EmitDiag(*diags, DiagnosticSeverity::kWarning, *path,
             "invalid " + std::string{scope_label} + " config.json key '" +
                 std::string{key} + "': expected " +
                 std::string{expected_desc});
  }
  field.reset();
}

void SanitizeStringEnum(std::string& field,
                        std::span<const std::string_view> allowed,
                        std::string_view key, std::string_view expected_desc,
                        const std::string* path, std::string_view scope_label,
                        std::vector<ResourceDiagnostic>* diags) {
  if (field.empty()) {
    return;
  }
  std::string norm = pike::ToLowerAscii(field);
  if (OneOf(norm, allowed)) {
    field = std::move(norm);
    return;
  }
  if (diags != nullptr && path != nullptr) {
    EmitDiag(*diags, DiagnosticSeverity::kWarning, *path,
             "invalid " + std::string{scope_label} + " config.json key '" +
                 std::string{key} + "': expected " +
                 std::string{expected_desc});
  }
  field.clear();
}

void SanitizeCompat(ProviderCompatConfig& compat, const std::string& prefix,
                    const std::string* path, std::string_view scope_label,
                    std::vector<ResourceDiagnostic>* diags) {
  SanitizeStringEnum(
      compat.max_tokens_field, kMaxTokensField, prefix + "max_tokens_field",
      "'max_tokens' or 'max_completion_tokens'", path, scope_label, diags);
  SanitizeStringEnum(
      compat.thinking_format, kThinkingFormat, prefix + "thinking_format",
      "'openai', 'openrouter', 'deepseek', 'qwen', 'zai', or 'none'", path,
      scope_label, diags);
  SanitizeStringEnum(compat.cache_control_format, kCacheControlFormat,
                     prefix + "cache_control_format", "'none' or 'anthropic'",
                     path, scope_label, diags);
}

ProviderCompatConfig MergeCompatConfig(const ProviderCompatConfig& base,
                                       const ProviderCompatConfig& over) {
  ProviderCompatConfig out = base;
  if (!over.max_tokens_field.empty()) {
    out.max_tokens_field = over.max_tokens_field;
  }
  if (!over.thinking_format.empty()) {
    out.thinking_format = over.thinking_format;
  }
  if (over.supports_developer_role.has_value()) {
    out.supports_developer_role = over.supports_developer_role;
  }
  if (over.supports_store.has_value()) {
    out.supports_store = over.supports_store;
  }
  if (over.supports_usage_in_streaming.has_value()) {
    out.supports_usage_in_streaming = over.supports_usage_in_streaming;
  }
  if (!over.cache_control_format.empty()) {
    out.cache_control_format = over.cache_control_format;
  }
  if (!over.tool_updates.empty()) out.tool_updates = over.tool_updates;
  if (over.force_adaptive_thinking.has_value()) {
    out.force_adaptive_thinking = over.force_adaptive_thinking;
  }
  return out;
}

ThinkingBudgetsConfig MergeThinkingBudgetsConfig(
    const ThinkingBudgetsConfig& base, const ThinkingBudgetsConfig& over) {
  ThinkingBudgetsConfig out = base;
  if (over.minimal.has_value()) out.minimal = over.minimal;
  if (over.low.has_value()) out.low = over.low;
  if (over.medium.has_value()) out.medium = over.medium;
  if (over.high.has_value()) out.high = over.high;
  return out;
}

void SanitizeSettings(Settings& s, const std::string* path,
                      std::string_view scope_label,
                      std::vector<ResourceDiagnostic>* diags) {
  if (s.http_proxy && s.http_proxy->empty()) s.http_proxy.reset();
  if (s.shell_path && pike::TrimAscii(*s.shell_path).empty()) {
    s.shell_path.reset();
  }
  if (s.shell_command_prefix && s.shell_command_prefix->empty()) {
    s.shell_command_prefix.reset();
  }
  if (s.thinking_budgets) {
    auto check_budget = [&](std::string_view key,
                            std::optional<std::int32_t>& val) {
      if (!val || *val > 0) return;
      if (diags != nullptr && path != nullptr) {
        EmitDiag(*diags, DiagnosticSeverity::kWarning, *path,
                 "invalid " + std::string{scope_label} +
                     " config.json key 'thinking_budgets." + std::string{key} +
                     "': expected a positive integer");
      }
      val.reset();
    };
    check_budget("minimal", s.thinking_budgets->minimal);
    check_budget("low", s.thinking_budgets->low);
    check_budget("medium", s.thinking_budgets->medium);
    check_budget("high", s.thinking_budgets->high);
    if (!s.thinking_budgets->minimal && !s.thinking_budgets->low &&
        !s.thinking_budgets->medium && !s.thinking_budgets->high) {
      s.thinking_budgets.reset();
    }
  }
  SanitizeOptionalEnum(s.cache_retention, kCacheRetention, "cache_retention",
                       "'short', 'long', or 'none'", path, scope_label, diags);
  SanitizeOptionalEnum(s.prompt_cache_scope, kCacheScope, "prompt_cache_scope",
                       "'prefix', 'session', or 'off'", path, scope_label,
                       diags);
  std::erase_if(s.compaction.model_overrides, [](const auto& kv) {
    return !kv.second.reserve_tokens && !kv.second.keep_recent_tokens;
  });
  for (auto& [pname, cfg] : s.providers) {
    if (cfg.protocol.empty()) cfg.protocol = "anthropic_messages";
    SanitizeOptionalEnum(cfg.prompt_cache_scope, kCacheScope,
                         "providers." + pname + ".prompt_cache_scope",
                         "'prefix', 'session', or 'off'", path, scope_label,
                         diags);
    if (cfg.compat) {
      SanitizeCompat(*cfg.compat, "providers." + pname + ".compat.", path,
                     scope_label, diags);
    }
    for (std::size_t model_index = 0; model_index < cfg.models.size();
         ++model_index) {
      DeclaredModelConfig& m = cfg.models[model_index];
      m.context_window = std::max<std::int64_t>(0, m.context_window);
      m.max_output_tokens = std::max<std::int64_t>(0, m.max_output_tokens);
      if (m.compat) {
        SanitizeCompat(*m.compat,
                       "providers." + pname + ".models[" +
                           std::to_string(model_index) + "].compat.",
                       path, scope_label, diags);
      }
      if (m.pricing) {
        const std::string prefix = "providers." + pname + ".models[" +
                                   std::to_string(model_index) + "].pricing.";
        auto clamp_rate = [&](std::string_view key, double& rate) {
          if (std::isfinite(rate) && rate >= 0.0) return;
          if (diags != nullptr && path != nullptr) {
            EmitDiag(*diags, DiagnosticSeverity::kWarning, *path,
                     "invalid " + std::string{scope_label} +
                         " config.json key '" + prefix + std::string{key} +
                         "': expected a finite non-negative number; using 0");
          }
          rate = 0.0;
        };
        clamp_rate("input_per_million", m.pricing->input_per_million);
        clamp_rate("output_per_million", m.pricing->output_per_million);
        clamp_rate("cache_read_per_million", m.pricing->cache_read_per_million);
        clamp_rate("cache_write_per_million",
                   m.pricing->cache_write_per_million);
        if (m.pricing->cache_write_1h_per_million &&
            (!std::isfinite(*m.pricing->cache_write_1h_per_million) ||
             *m.pricing->cache_write_1h_per_million < 0.0)) {
          if (diags != nullptr && path != nullptr) {
            EmitDiag(*diags, DiagnosticSeverity::kWarning, *path,
                     "invalid " + std::string{scope_label} +
                         " config.json key '" + prefix +
                         "cache_write_1h_per_million': expected a finite "
                         "non-negative number; using cache_write_per_million");
          }
          m.pricing->cache_write_1h_per_million.reset();
        }
      }
    }
  }
}

std::optional<std::string> ReadConfigText(
    const std::string& path, std::string_view scope_label,
    std::vector<ResourceDiagnostic>& diags,
    const std::string& project_root = {}) {
  std::error_code ec;
  if (path.empty() || !fs::exists(fs::path{path}, ec) || ec) {
    return std::nullopt;
  }
  auto raw =
      project_root.empty()
          ? pike::ReadFileToString(path)
          : pike::ReadFileWithin(project_root, path, std::size_t{1024} * 1024U);
  if (!raw) {
    EmitDiag(diags, DiagnosticSeverity::kError, path,
             "failed to read " + std::string{scope_label} +
                 " config.json: " + raw.error().message);
    return std::nullopt;
  }
  if (raw->starts_with("\xEF\xBB\xBF")) raw->erase(0, 3);
  return std::move(*raw);
}

std::optional<pike::json::Doc> ParseConfigText(
    const std::optional<std::string>& content, const std::string& path,
    std::string_view scope_label, std::vector<ResourceDiagnostic>& diags) {
  if (!content) {
    return std::nullopt;
  }
  auto parsed = pike::json::ParseDoc(*content);
  if (!parsed) {
    EmitDiag(diags, DiagnosticSeverity::kError, path,
             "failed to parse " + std::string{scope_label} +
                 " config.json: " + parsed.error().message);
    return std::nullopt;
  }
  if (!parsed->Root().IsObject()) {
    EmitDiag(diags, DiagnosticSeverity::kError, path,
             "invalid " + std::string{scope_label} +
                 " config.json: expected a JSON object");
    return std::nullopt;
  }
  return std::move(*parsed);
}

Settings DecodeSettingsDoc(pike::json::View root, const std::string& path,
                           std::string_view scope_label,
                           std::vector<ResourceDiagnostic>& diags) {
  std::vector<pike::json::DecodeWarning> warnings;
  Settings out{};
  (void)pike::json::FromJson(
      root, out,
      {.unknown_keys = pike::json::UnknownKeyPolicy::kWarn,
       .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
       .ignored_root_keys = kIgnoredRootKeys,
       .warnings = &warnings});
  for (const auto& w : warnings) {
    const bool unk = w.kind == pike::json::DecodeWarningKind::kUnknownKey;
    EmitDiag(
        diags, DiagnosticSeverity::kWarning, path,
        (unk ? "unknown " : "invalid ") + std::string{scope_label} +
            " config.json key '" + w.path + "'" +
            (unk ? " (ignored)"
                 : (": " + std::string{StripFieldPrefix(w.message, w.path)})));
  }
  SanitizeSettings(out, &path, scope_label, &diags);
  return out;
}

pike::json::Object& SubObj(pike::json::Object& root, std::string_view key) {
  auto it = root.find(key);
  if (it == root.end() || !it->second.IsObject()) {
    it = root.insert_or_assign(std::string{key},
                               pike::json::Value{pike::json::Object{}})
             .first;
  }
  return *it->second.AsObject();
}

template <typename M>
struct PatchField {
  std::string_view s1{}, s2{}, key{};
  M UserSettingsPatch::* member{};
};

template <typename M>
constexpr PatchField<M> P(std::string_view s1, std::string_view s2,
                          std::string_view key,
                          M UserSettingsPatch::* m) noexcept {
  return {s1, s2, key, m};
}

constexpr auto kPatchFields = std::tuple{
    P("", "", "default_thinking", &UserSettingsPatch::default_thinking),
    P("compaction", "", "enabled", &UserSettingsPatch::auto_compaction_enabled),
    P("retry", "", "enabled", &UserSettingsPatch::auto_retry_enabled),
    P("tui", "", "default_provider", &UserSettingsPatch::default_provider),
    P("tui", "", "theme", &UserSettingsPatch::theme),
    P("tui", "", "double_escape_action",
      &UserSettingsPatch::double_escape_action),
    P("tui", "", "tree_filter_mode", &UserSettingsPatch::tree_filter_mode),
    P("tui", "", "mode", &UserSettingsPatch::tui_mode),
    P("tui", "", "fullscreen_exit_output",
      &UserSettingsPatch::fullscreen_exit_output),
    P("tui", "", "fullscreen_scrollbar",
      &UserSettingsPatch::fullscreen_scrollbar),
    P("tui", "", "fullscreen_copy_on_select",
      &UserSettingsPatch::fullscreen_copy_on_select),
    P("tui", "", "hide_thinking_block",
      &UserSettingsPatch::hide_thinking_block),
    P("tui", "", "editor_padding_x", &UserSettingsPatch::editor_padding_x),
    P("tui", "", "output_pad", &UserSettingsPatch::output_pad),
    P("tui", "", "autocomplete_max_visible",
      &UserSettingsPatch::autocomplete_max_visible),
    P("tui", "", "show_hardware_cursor",
      &UserSettingsPatch::show_hardware_cursor),
    P("tui", "terminal", "show_images", &UserSettingsPatch::show_images),
    P("tui", "terminal", "image_width_cells",
      &UserSettingsPatch::image_width_cells),
    P("tui", "terminal", "clear_on_shrink",
      &UserSettingsPatch::clear_on_shrink),
    P("tui", "terminal", "show_terminal_progress",
      &UserSettingsPatch::show_terminal_progress),
    P("tui", "images", "auto_resize", &UserSettingsPatch::auto_resize_images),
    P("tui", "images", "block_images", &UserSettingsPatch::block_images),
};

template <typename MapT, typename ConvertFn>
void ApplyMapPatch(pike::json::Object& parent, std::string_view key,
                   const MapT& patch_map, const ConvertFn& to_value) {
  if (patch_map.empty()) return;
  const auto it = parent.find(key);
  const bool had = (it != parent.end() && it->second.IsObject());
  const bool has_upsert = std::ranges::any_of(patch_map, [](const auto& kv) {
    return !kv.first.empty() && kv.second.has_value();
  });
  if (!had && !has_upsert) return;
  auto& obj = SubObj(parent, key);
  for (const auto& [k, opt] : patch_map) {
    if (k.empty()) continue;
    if (opt) {
      if (auto v = to_value(*opt)) obj[k] = std::move(*v);
    } else {
      obj.erase(k);
    }
  }
  if (obj.empty()) parent.erase(std::string{key});
}

void ApplyPatchToJsonObject(pike::json::Object& root,
                            const UserSettingsPatch& patch) {
  std::apply(
      [&](const auto&... f) {
        (([&] {
           if (const auto& opt = patch.*(f.member); opt.has_value()) {
             pike::json::Object* dst = &root;
             if (!f.s1.empty()) dst = &SubObj(*dst, f.s1);
             if (!f.s2.empty()) dst = &SubObj(*dst, f.s2);
             (*dst)[std::string{f.key}] = pike::json::Value{*opt};
           }
         }()),
         ...);
      },
      kPatchFields);

  if (patch.clear_default_model) {
    root.erase("default_model");
  } else if (patch.default_model) {
    root["default_model"] = *patch.default_model;
  }
  if (patch.default_project_trust) {
    root["default_project_trust"] =
        std::string{DefaultProjectTrustName(*patch.default_project_trust)};
  }
  if (patch.steering_mode) {
    root["steering_mode"] =
        std::string{QueueDeliveryModeName(*patch.steering_mode)};
  }
  if (patch.follow_up_mode) {
    root["follow_up_mode"] =
        std::string{QueueDeliveryModeName(*patch.follow_up_mode)};
  }
  if (patch.clear_enabled_models) {
    root.erase("enabled_models");
  } else if (patch.enabled_models) {
    root["enabled_models"] = pike::json::Value{pike::json::Array(
        patch.enabled_models->begin(), patch.enabled_models->end())};
  }
  ApplyMapPatch(root, "providers", patch.providers,
                [](const ProviderEndpointConfig& cfg) {
                  return pike::json::Parse(pike::json::ToJsonString(cfg));
                });
  if (!patch.model_thinking_levels.empty()) {
    ApplyMapPatch(
        SubObj(root, "tui"), "model_thinking_levels",
        patch.model_thinking_levels, [](const std::string& s) {
          return std::optional<pike::json::Value>{pike::json::Value{s}};
        });
  }
  if (patch.quiet_startup) {
    auto& tui = SubObj(root, "tui");
    tui["quiet_startup"] =
        (*patch.quiet_startup == "true" || *patch.quiet_startup == "false")
            ? pike::json::Value{*patch.quiet_startup == "true"}
            : pike::json::Value{*patch.quiet_startup};
  }
  if (patch.fullscreen_wheel_scroll_lines) {
    const std::string_view raw = *patch.fullscreen_wheel_scroll_lines;
    int v = 0;
    const auto [ptr, ec] =
        std::from_chars(raw.data(), raw.data() + raw.size(), v);
    SubObj(root, "tui")["fullscreen_wheel_scroll_lines"] =
        (raw != "auto" && ec == std::errc{} && ptr == raw.data() + raw.size() &&
         v >= 1 && v <= 100)
            ? pike::json::Value{v}
            : pike::json::Value{std::string{raw}};
  }
}

}  // namespace

std::string_view DefaultProjectTrustName(DefaultProjectTrust trust) noexcept {
  switch (trust) {
    case DefaultProjectTrust::kNever:
      return "never";
    case DefaultProjectTrust::kAsk:
      return "ask";
  }
  return "ask";
}

std::optional<DefaultProjectTrust> ParseDefaultProjectTrust(
    std::string_view value) noexcept {
  if (value == "ask") return DefaultProjectTrust::kAsk;
  if (value == "never") return DefaultProjectTrust::kNever;
  return std::nullopt;
}

std::string_view QueueDeliveryModeName(QueueDeliveryMode mode) noexcept {
  return mode == QueueDeliveryMode::kAll ? "all" : "one_at_a_time";
}

std::optional<QueueDeliveryMode> ParseQueueDeliveryMode(
    std::string_view value) noexcept {
  if (value == "all") return QueueDeliveryMode::kAll;
  if (value == "one_at_a_time") return QueueDeliveryMode::kOneAtATime;
  return std::nullopt;
}

std::optional<ToolModifier> ParseToolModifier(std::string_view entry) noexcept {
  const auto trimmed = pike::TrimAscii(entry);
  if (trimmed.size() < 2 || (trimmed.front() != '+' && trimmed.front() != '-'))
    return std::nullopt;
  return ToolModifier{pike::TrimAscii(trimmed.substr(1)),
                      trimmed.front() == '+'};
}
bool IsToolModifier(std::string_view entry) noexcept {
  return ParseToolModifier(entry).has_value();
}

std::vector<std::string> ApplyToolModifiers(
    const std::vector<std::string>& base,
    const std::vector<std::string>& entries) {
  std::vector<std::string> result;
  std::set<std::string> seen;
  for (const std::string& b : base) {
    if (const std::string_view t = pike::TrimAscii(b);
        !t.empty() && seen.insert(std::string{t}).second) {
      result.emplace_back(t);
    }
  }
  for (const std::string& raw : entries) {
    const auto modifier = ParseToolModifier(raw);
    if (!modifier) continue;
    const std::string name{modifier->name};
    if (modifier->enable) {
      if (seen.insert(name).second) result.push_back(name);
    } else if (seen.erase(name) > 0) {
      std::erase(result, name);
    }
  }
  return result;
}

namespace {

// Decodes `user_json` and `project_json` into the three `Settings` values.
void DecodeLoadedSettings(LoadedSettings& out) {
  if (const auto user_doc = ParseConfigText(out.user_json, out.user_path,
                                            "user", out.diagnostics)) {
    out.user = DecodeSettingsDoc(user_doc->Root(), out.user_path, "user",
                                 out.diagnostics);
  }
  out.merged = out.user;

  const auto proj_doc = ParseConfigText(out.project_json, out.project_path,
                                        "project", out.diagnostics);
  if (!proj_doc) return;

  out.project_loaded = true;
  out.project = DecodeSettingsDoc(proj_doc->Root(), out.project_path, "project",
                                  out.diagnostics);

  if (out.project.http_proxy) {
    out.diagnostics.push_back(
        {.severity = DiagnosticSeverity::kWarning,
         .scope = "settings",
         .path = out.project_path,
         .message = "ignoring http_proxy in " + out.project_path +
                    ": only the user's config.json can set the proxy"});
  }

  const auto base_tools = out.merged.default_tools;
  const auto base_thinking_budgets = out.merged.thinking_budgets;
  const auto base_providers = out.merged.providers;
  (void)pike::json::FromJson(
      proj_doc->Root(), out.merged,
      {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
       .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
       .merge_maps = true,
       .include_root_field = [](std::string_view key) {
         return key != "default_project_trust" && key != "http_proxy";
       }});

  if (base_thinking_budgets) {
    if (out.project.thinking_budgets) {
      out.merged.thinking_budgets = MergeThinkingBudgetsConfig(
          *base_thinking_budgets, *out.project.thinking_budgets);
    } else if (const auto tb = proj_doc->Root().Find("thinking_budgets");
               tb && !tb.IsNull()) {
      out.merged.thinking_budgets = base_thinking_budgets;
    }
  }
  for (const auto& [pname, pcfg] : out.project.providers) {
    if (!pcfg.compat.has_value()) continue;
    const auto bit = base_providers.find(pname);
    if (bit == base_providers.end()) continue;
    const auto& base_compat = bit->second.compat;
    if (!base_compat.has_value()) continue;
    out.merged.providers[pname].compat =
        MergeCompatConfig(*base_compat, *pcfg.compat);
  }

  if (base_tools && out.project.default_tools &&
      !out.project.default_tools->empty() &&
      std::ranges::all_of(*out.project.default_tools, IsToolModifier)) {
    std::vector<std::string> combined = *base_tools;
    combined.insert(combined.end(), out.project.default_tools->begin(),
                    out.project.default_tools->end());
    out.merged.default_tools = std::move(combined);
  }
  SanitizeSettings(out.merged, nullptr, "merged", nullptr);
}

}  // namespace

LoadedSettings LoadSettings(std::string_view cwd, std::string_view config_dir,
                            bool project_trusted) {
  LoadedSettings out;
  out.user_path =
      config_dir.empty() ? std::string{} : UserConfigPath(config_dir);
  out.project_path = ProjectConfigPath(ResolvePath(cwd));
  out.user_json = ReadConfigText(out.user_path, "user", out.diagnostics);
  if (project_trusted) {
    out.project_json = ReadConfigText(out.project_path, "project",
                                      out.diagnostics, ResolvePath(cwd));
  }
  DecodeLoadedSettings(out);
  return out;
}

LoadedSettings ApplyUserSettingsPatch(const LoadedSettings& loaded,
                                      const UserSettingsPatch& patch) {
  LoadedSettings out;
  out.user_path = loaded.user_path;
  out.project_path = loaded.project_path;
  out.project_json = loaded.project_json;
  auto root = pike::json::Parse(loaded.user_json.value_or("{}"));
  if (!root || !root->IsObject()) {
    root = pike::json::Value{pike::json::Object{}};
  }
  ApplyPatchToJsonObject(*root->AsObject(), patch);
  out.user_json = pike::json::WritePretty(*root);
  DecodeLoadedSettings(out);
  return out;
}

pike::Status UpdateUserSettings(std::string_view config_dir,
                                const UserSettingsPatch& patch) {
  if (config_dir.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot update user config: config_dir is empty");
  }
  const std::string config_path = UserConfigPath(config_dir);
  std::error_code ec;
  pike::json::Value root{pike::json::Object{}};
  if (fs::exists(fs::path{config_path}, ec) && !ec) {
    auto raw = pike::ReadFileToString(config_path);
    if (!raw) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to read config.json: " + raw.error().message);
    }
    std::string_view content = *raw;
    if (content.starts_with("\xEF\xBB\xBF")) content.remove_prefix(3);
    if (!pike::TrimAscii(content).empty()) {
      auto parsed = pike::json::Parse(content);
      if (!parsed) {
        return pike::Fail(
            pike::ErrorCode::kParseError,
            "failed to parse existing config.json: " + parsed.error().message);
      }
      if (!parsed->IsObject()) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          "invalid existing config.json: expected JSON object");
      }
      root = std::move(*parsed);
    }
  }

  ApplyPatchToJsonObject(*root.AsObject(), patch);

  std::string serialized = pike::json::WritePretty(root);
  if (serialized.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize config.json");
  }
  serialized.push_back('\n');

  return pike::WriteFileAtomically(config_path, serialized,
                                   {.mode = 0644,
                                    .create_parent_dirs = true,
                                    .fsync = false,
                                    .label = "config.json"});
}

}  // namespace pike::config
