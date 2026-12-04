#include "pike/config/Settings.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike_json/JsonWrite.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::config {
namespace settings_codec {

using BoolOrString = std::variant<bool, std::string>;
using NumberOrString = std::variant<double, std::string>;

struct ProviderEndpointWriteWire {
  std::optional<std::string> protocol{};
  std::optional<std::string> base_url{};
  std::optional<std::string> api_key_env{};
  std::optional<std::map<std::string, std::string>> extra_headers{};
  std::optional<std::string> prompt_cache_scope{};
  std::optional<std::vector<DeclaredModelConfig>> models{};
};

template <typename IntT>
void AssignNonNeg(double src, IntT& dst) noexcept {
  if (!std::isfinite(src) || src < 0.0) {
    return;
  }
  constexpr double kMax = static_cast<double>(std::numeric_limits<IntT>::max());
  dst = src >= kMax ? std::numeric_limits<IntT>::max() : static_cast<IntT>(src);
}

template <typename MemberPtr>
struct MemberOwner;
template <typename ClassT, typename FieldT>
struct MemberOwner<FieldT ClassT::*> {
  using Type = ClassT;
};

template <auto Member>
consteval auto NonNegField() {
  using ClassT = typename MemberOwner<decltype(Member)>::Type;
  return glz::custom<
      [](ClassT& obj, double v) { AssignNonNeg(v, obj.*Member); }, Member>;
}

inline std::string NormalizeBoolOrString(const BoolOrString& src) {
  if (const bool* b = std::get_if<bool>(&src)) {
    return *b ? std::string{"true"} : std::string{"false"};
  }
  return std::get<std::string>(src);
}

inline bool OneOf(std::string_view v,
                  std::initializer_list<std::string_view> allowed) noexcept {
  return std::find(allowed.begin(), allowed.end(), v) != allowed.end();
}

}  // namespace settings_codec
}  // namespace pike::config

template <>
struct glz::meta<pike::config::CompactionModelOverride> {
  using T = pike::config::CompactionModelOverride;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value =
      glz::object("reserve_tokens", &T::reserve_tokens, "keep_recent_tokens",
                  &T::keep_recent_tokens);
};

template <>
struct glz::meta<pike::config::CompactionSettings> {
  using T = pike::config::CompactionSettings;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "enabled", &T::enabled, "reserve_tokens",
      pike::config::settings_codec::NonNegField<&T::reserve_tokens>(),
      "keep_recent_tokens",
      pike::config::settings_codec::NonNegField<&T::keep_recent_tokens>(),
      "model_overrides", &T::model_overrides);
};

template <>
struct glz::meta<pike::config::BranchSummarySettings> {
  using T = pike::config::BranchSummarySettings;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "reserve_tokens",
      pike::config::settings_codec::NonNegField<&T::reserve_tokens>(),
      "skip_prompt", &T::skip_prompt);
};

template <>
struct glz::meta<pike::config::RetrySettings> {
  using T = pike::config::RetrySettings;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "enabled", &T::enabled, "max_retries",
      pike::config::settings_codec::NonNegField<&T::max_retries>(),
      "base_delay_ms",
      pike::config::settings_codec::NonNegField<&T::base_delay_ms>(),
      "max_agent_delay_ms",
      pike::config::settings_codec::NonNegField<&T::max_agent_delay_ms>());
};

template <>
struct glz::meta<pike::config::TerminalSettings> {
  using T = pike::config::TerminalSettings;
  using BS = pike::config::settings_codec::BoolOrString;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "show_images", &T::show_images, "image_width_cells",
      pike::config::settings_codec::NonNegField<&T::image_width_cells>(),
      "clear_on_shrink", &T::clear_on_shrink, "show_terminal_progress",
      &T::show_terminal_progress, "hyperlinks",
      glz::custom<[](T& s, const BS& v) {
        auto norm = pike::config::settings_codec::NormalizeBoolOrString(v);
        if (pike::config::settings_codec::OneOf(norm,
                                                {"auto", "true", "false"})) {
          s.hyperlinks = std::move(norm);
        }
      },
                  &T::hyperlinks>,
      "images",
      glz::custom<[](T& s, const BS& v) {
        auto norm = pike::config::settings_codec::NormalizeBoolOrString(v);
        if (pike::config::settings_codec::OneOf(
                norm, {"kitty", "iterm2", "auto", "false"})) {
          s.images = std::move(norm);
        }
      },
                  &T::images>,
      "true_color",
      glz::custom<[](T& s, const BS& v) {
        auto norm = pike::config::settings_codec::NormalizeBoolOrString(v);
        if (pike::config::settings_codec::OneOf(norm,
                                                {"auto", "true", "false"})) {
          s.true_color = std::move(norm);
        }
      },
                  &T::true_color>);
};

template <>
struct glz::meta<pike::config::MarkdownSettings> {
  using T = pike::config::MarkdownSettings;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value =
      glz::object("code_block_indent", &T::code_block_indent, "mermaid",
                  glz::custom<[](T& s, std::string v) {
                    if (pike::config::settings_codec::OneOf(
                            v, {"off", "final", "streaming"})) {
                      s.mermaid = std::move(v);
                    }
                  },
                              &T::mermaid>);
};

template <>
struct glz::meta<pike::config::TuiSettings> {
  using T = pike::config::TuiSettings;
  using BS = pike::config::settings_codec::BoolOrString;
  using NS = pike::config::settings_codec::NumberOrString;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "default_provider", &T::default_provider, "model_thinking_levels",
      &T::model_thinking_levels, "theme", &T::theme, "mode",
      glz::custom<[](T& s, std::string v) {
        if (pike::config::settings_codec::OneOf(v, {"fullscreen", "regular"})) {
          s.mode = std::move(v);
        }
      },
                  &T::mode>,
      "quiet_startup",
      glz::custom<[](T& s, const BS& v) {
        auto norm = pike::config::settings_codec::NormalizeBoolOrString(v);
        if (pike::config::settings_codec::OneOf(norm,
                                                {"false", "true", "header"})) {
          s.quiet_startup = std::move(norm);
        }
      },
                  &T::quiet_startup>,
      "hide_thinking_block", &T::hide_thinking_block, "show_cache_miss_notices",
      &T::show_cache_miss_notices, "enable_skill_commands",
      &T::enable_skill_commands, "external_editor", &T::external_editor,
      "double_escape_action",
      glz::custom<[](T& s, std::string v) {
        if (pike::config::settings_codec::OneOf(v, {"tree", "fork", "none"})) {
          s.double_escape_action = std::move(v);
        }
      },
                  &T::double_escape_action>,
      "tree_filter_mode",
      glz::custom<[](T& s, std::string v) {
        if (pike::config::settings_codec::OneOf(
                v,
                {"default", "no_tools", "user_only", "labeled_only", "all"})) {
          s.tree_filter_mode = std::move(v);
        }
      },
                  &T::tree_filter_mode>,
      "editor_padding_x",
      pike::config::settings_codec::NonNegField<&T::editor_padding_x>(),
      "output_pad", pike::config::settings_codec::NonNegField<&T::output_pad>(),
      "autocomplete_max_visible",
      pike::config::settings_codec::NonNegField<&T::autocomplete_max_visible>(),
      "show_hardware_cursor", &T::show_hardware_cursor,
      "fullscreen_exit_output",
      glz::custom<[](T& s, std::string v) {
        if (pike::config::settings_codec::OneOf(
                v, {"transcript", "resume_hint"})) {
          s.fullscreen_exit_output = std::move(v);
        }
      },
                  &T::fullscreen_exit_output>,
      "fullscreen_scrollbar",
      glz::custom<[](T& s, std::string v) {
        if (pike::config::settings_codec::OneOf(v,
                                                {"auto", "always", "hidden"})) {
          s.fullscreen_scrollbar = std::move(v);
        }
      },
                  &T::fullscreen_scrollbar>,
      "fullscreen_copy_on_select", &T::fullscreen_copy_on_select,
      "fullscreen_wheel_scroll_lines",
      glz::custom<[](T& s, const NS& v) {
        if (const auto* str = std::get_if<std::string>(&v)) {
          if (*str == "auto") {
            s.fullscreen_wheel_scroll_lines = "auto";
          }
        } else if (const auto* num = std::get_if<double>(&v);
                   num != nullptr && std::isfinite(*num)) {
          s.fullscreen_wheel_scroll_lines =
              std::to_string(std::clamp(static_cast<int>(*num), 1, 100));
        }
      },
                  &T::fullscreen_wheel_scroll_lines>,
      "branch_summary", &T::branch_summary, "terminal", &T::terminal, "images",
      &T::images, "markdown", &T::markdown);
};

template <>
struct glz::meta<pike::config::Settings> {
  using T = pike::config::Settings;
  using NS = pike::config::settings_codec::NumberOrString;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "default_model", &T::default_model, "default_thinking",
      &T::default_thinking, "default_tools", &T::default_tools,
      "enabled_models", &T::enabled_models, "providers", &T::providers,
      "compaction", &T::compaction, "retry", &T::retry, "tui", &T::tui,
      "skill_dirs", &T::skill_dirs, "prompt_dirs", &T::prompt_dirs,
      "theme_dirs", &T::theme_dirs, "default_project_trust",
      glz::custom<[](T& s, const std::string& v) {
        if (const auto p = pike::config::ParseDefaultProjectTrust(v)) {
          s.default_project_trust = *p;
        }
      },
                  [](const T& s) {
                    return pike::config::DefaultProjectTrustName(
                        s.default_project_trust);
                  }>,
      "steering_mode",
      glz::custom<[](T& s, const std::string& v) {
        if (const auto m = pike::config::ParseQueueDeliveryMode(v)) {
          s.steering_mode = *m;
        }
      },
                  [](const T& s) {
                    return pike::config::QueueDeliveryModeName(s.steering_mode);
                  }>,
      "follow_up_mode",
      glz::custom<[](T& s, const std::string& v) {
        if (const auto m = pike::config::ParseQueueDeliveryMode(v)) {
          s.follow_up_mode = *m;
        }
      },
                  [](const T& s) {
                    return pike::config::QueueDeliveryModeName(
                        s.follow_up_mode);
                  }>,
      "http_proxy", &T::http_proxy, "http_idle_timeout_ms",
      glz::custom<[](T& s, const NS& v) {
        if (const auto* str = std::get_if<std::string>(&v)) {
          if (*str == "disabled") {
            s.http_idle_timeout_ms = 0;
          }
        } else if (const auto* num = std::get_if<double>(&v);
                   num != nullptr && std::isfinite(*num) && *num >= 0.0) {
          s.http_idle_timeout_ms = static_cast<std::uint64_t>(*num);
        }
      },
                  &T::http_idle_timeout_ms>);
};

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr glz::opts kWireReadOpts{.error_on_unknown_keys = false};

constexpr auto kGlobalOnlyKeys = std::to_array<std::string_view>({
    "default_project_trust",
});

void EmitDiag(std::vector<ResourceDiagnostic>& diagnostics,
              DiagnosticSeverity severity, const std::string& path,
              std::string message) {
  diagnostics.push_back(ResourceDiagnostic{
      .severity = severity,
      .scope = "config",
      .path = path,
      .message = std::move(message),
  });
}

template <typename StructT>
void CheckUnknownKeys(const glz::generic::object_t& obj,
                      const std::string& path, std::string_view scope_label,
                      std::vector<ResourceDiagnostic>& diagnostics,
                      std::string_view prefix = {}) {
  constexpr auto kKeys = glz::reflect<StructT>::keys;
  for (const auto& [key, val] : obj) {
    (void)val;
    if (prefix.empty() && key == "$schema") {
      continue;
    }
    if (std::find(kKeys.begin(), kKeys.end(), key) == kKeys.end()) {
      const std::string full_key =
          prefix.empty() ? key : (std::string{prefix} + "." + key);
      EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
               "unknown " + std::string{scope_label} + " config.json key '" +
                   full_key + "' (ignored)");
    }
  }
}

template <typename StructT>
void CheckSubObjectKeys(const glz::generic::object_t& parent,
                        std::string_view field, const std::string& path,
                        std::string_view scope_label,
                        std::vector<ResourceDiagnostic>& diagnostics,
                        std::string_view prefix = {}) {
  const auto it = parent.find(field);
  if (it == parent.end() || !it->second.is_object()) {
    return;
  }
  const std::string full_key =
      prefix.empty() ? std::string{field}
                     : (std::string{prefix} + "." + std::string{field});
  CheckUnknownKeys<StructT>(it->second.get_object(), path, scope_label,
                            diagnostics, full_key);
}

void ValidateConfigTreeKeys(const glz::generic::object_t& obj,
                            const std::string& path,
                            std::string_view scope_label,
                            std::vector<ResourceDiagnostic>& diagnostics) {
  CheckUnknownKeys<Settings>(obj, path, scope_label, diagnostics);

  if (const auto it = obj.find("providers");
      it != obj.end() && it->second.is_object()) {
    for (const auto& [pname, pval] : it->second.get_object()) {
      if (!pval.is_object()) {
        continue;
      }
      const std::string p_prefix = "providers." + pname;
      const auto& pobj = pval.get_object();
      CheckUnknownKeys<ProviderEndpointConfig>(pobj, path, scope_label,
                                               diagnostics, p_prefix);
      if (const auto mit = pobj.find("models");
          mit != pobj.end() && mit->second.is_array()) {
        const auto& arr = mit->second.get_array();
        for (std::size_t i = 0; i < arr.size(); ++i) {
          if (!arr[i].is_object()) {
            continue;
          }
          const std::string m_prefix =
              p_prefix + ".models[" + std::to_string(i) + "]";
          CheckUnknownKeys<DeclaredModelConfig>(
              arr[i].get_object(), path, scope_label, diagnostics, m_prefix);
          CheckSubObjectKeys<DeclaredModelPricingConfig>(
              arr[i].get_object(), "pricing", path, scope_label, diagnostics,
              m_prefix);
        }
      }
    }
  }

  CheckSubObjectKeys<CompactionSettings>(obj, "compaction", path, scope_label,
                                         diagnostics);
  if (const auto cit = obj.find("compaction");
      cit != obj.end() && cit->second.is_object()) {
    const auto& cobj = cit->second.get_object();
    if (const auto oit = cobj.find("model_overrides");
        oit != cobj.end() && oit->second.is_object()) {
      for (const auto& [model_key, mval] : oit->second.get_object()) {
        if (!mval.is_object()) {
          continue;
        }
        CheckUnknownKeys<CompactionModelOverride>(
            mval.get_object(), path, scope_label, diagnostics,
            "compaction.model_overrides." + model_key);
      }
    }
  }
  CheckSubObjectKeys<RetrySettings>(obj, "retry", path, scope_label,
                                    diagnostics);

  if (const auto it = obj.find("tui");
      it != obj.end() && it->second.is_object()) {
    const auto& tobj = it->second.get_object();
    CheckUnknownKeys<TuiSettings>(tobj, path, scope_label, diagnostics, "tui");
    CheckSubObjectKeys<BranchSummarySettings>(tobj, "branch_summary", path,
                                              scope_label, diagnostics, "tui");
    CheckSubObjectKeys<TerminalSettings>(tobj, "terminal", path, scope_label,
                                         diagnostics, "tui");
    CheckSubObjectKeys<ImageSettings>(tobj, "images", path, scope_label,
                                      diagnostics, "tui");
    CheckSubObjectKeys<MarkdownSettings>(tobj, "markdown", path, scope_label,
                                         diagnostics, "tui");
  }
}

void SanitizeSettings(Settings& s) {
  if (s.http_proxy.has_value() && s.http_proxy->empty()) {
    s.http_proxy.reset();
  }
  auto clamp_rate = [](double& rate) {
    if (!std::isfinite(rate) || rate < 0.0) {
      rate = 0.0;
    }
  };
  for (auto& [_, cfg] : s.providers) {
    if (cfg.protocol.empty()) {
      cfg.protocol = "anthropic_messages";
    }
    for (DeclaredModelConfig& model : cfg.models) {
      model.context_window = std::max<std::int64_t>(0, model.context_window);
      model.max_output_tokens =
          std::max<std::int64_t>(0, model.max_output_tokens);
      if (model.pricing.has_value()) {
        auto& p = *model.pricing;
        clamp_rate(p.input_per_million);
        clamp_rate(p.output_per_million);
        clamp_rate(p.cache_read_per_million);
        clamp_rate(p.cache_write_per_million);
        if (p.cache_write_1h_per_million.has_value() &&
            (!std::isfinite(*p.cache_write_1h_per_million) ||
             *p.cache_write_1h_per_million < 0.0)) {
          p.cache_write_1h_per_million = std::nullopt;
        }
      }
    }
  }
}

template <typename TargetT>
glz::error_ctx DecodeSingleField(const std::string& key,
                                 const glz::generic& val,
                                 std::string_view full_key,
                                 const std::string& path,
                                 std::string_view scope_label,
                                 std::vector<ResourceDiagnostic>& diagnostics,
                                 TargetT& out, bool emit_on_error = true) {
  glz::generic single = glz::generic::object_t{};
  single.get_object().emplace(key, val);
  const auto single_json = pike::json::Write(single);
  if (!single_json.has_value()) {
    return {};
  }
  TargetT probe{};
  const auto ec = glz::read<kWireReadOpts>(probe, *single_json);
  if (ec) {
    if (emit_on_error) {
      EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
               "invalid " + std::string{scope_label} + " config.json key '" +
                   std::string{full_key} + "': " + glz::format_error(ec));
    }
    return ec;
  }
  (void)glz::read<kWireReadOpts>(out, *single_json);
  return {};
}

template <typename TargetT>
TargetT DecodeObjectIsolated(const glz::generic::object_t& obj,
                             std::string_view prefix, const std::string& path,
                             std::string_view scope_label,
                             std::vector<ResourceDiagnostic>& diagnostics,
                             bool& tui_failed, bool& compaction_failed) {
  glz::generic wrapper = obj;
  const auto dumped = pike::json::Write(wrapper);
  TargetT out{};
  if (!dumped.has_value() || !glz::read<kWireReadOpts>(out, *dumped)) {
    return out;
  }

  // O(K) per-field isolation: probe each key independently so a single
  // mistyped field emits an exact diagnostic without discarding sibling keys.
  out = TargetT{};
  for (const auto& [key, val] : obj) {
    const bool defer_subobject = val.is_object() && prefix.empty() &&
                                 (key == "tui" || key == "compaction");
    const std::string full_key =
        prefix.empty() ? key : (std::string{prefix} + "." + key);
    if (DecodeSingleField<TargetT>(key, val, full_key, path, scope_label,
                                   diagnostics, out,
                                   /*emit_on_error=*/!defer_subobject)) {
      if (defer_subobject) {
        if (key == "tui") {
          tui_failed = true;
        } else {
          compaction_failed = true;
        }
      }
    }
  }
  return out;
}

CompactionSettings DecodeCompactionSettings(
    const glz::generic::object_t& obj, const std::string& path,
    std::string_view scope_label,
    std::vector<ResourceDiagnostic>& diagnostics) {
  CompactionSettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "model_overrides") {
      if (!val.is_object()) {
        EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
                 "invalid " + std::string{scope_label} +
                     " config.json key 'compaction.model_overrides': expected "
                     "a JSON object");
        continue;
      }
      for (const auto& [model_key, entry_val] : val.get_object()) {
        const std::string entry_prefix =
            "compaction.model_overrides." + model_key;
        if (!entry_val.is_object()) {
          EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
                   "invalid " + std::string{scope_label} +
                       " config.json key '" + entry_prefix +
                       "': expected a JSON object");
          continue;
        }
        bool ignored_tui = false;
        bool ignored_compaction = false;
        CompactionModelOverride parsed =
            DecodeObjectIsolated<CompactionModelOverride>(
                entry_val.get_object(), entry_prefix, path, scope_label,
                diagnostics, ignored_tui, ignored_compaction);
        if (parsed.reserve_tokens.has_value() ||
            parsed.keep_recent_tokens.has_value()) {
          out.model_overrides.emplace(model_key, parsed);
        }
      }
      continue;
    }
    (void)DecodeSingleField<CompactionSettings>(
        key, val, "compaction." + key, path, scope_label, diagnostics, out);
  }
  return out;
}

Settings DecodeSettings(const glz::generic::object_t& obj,
                        const std::string& path, std::string_view scope_label,
                        std::vector<ResourceDiagnostic>& diagnostics) {
  bool tui_failed = false;
  bool compaction_failed = false;
  Settings out = DecodeObjectIsolated<Settings>(
      obj, "", path, scope_label, diagnostics, tui_failed, compaction_failed);
  if (tui_failed) {
    if (const auto it = obj.find("tui");
        it != obj.end() && it->second.is_object()) {
      bool ignored_tui = false;
      bool ignored_compaction = false;
      out.tui = DecodeObjectIsolated<TuiSettings>(
          it->second.get_object(), "tui", path, scope_label, diagnostics,
          ignored_tui, ignored_compaction);
    }
  }
  if (compaction_failed) {
    if (const auto it = obj.find("compaction");
        it != obj.end() && it->second.is_object()) {
      out.compaction = DecodeCompactionSettings(it->second.get_object(), path,
                                                scope_label, diagnostics);
    }
  }
  for (auto& [pname, cfg] : out.providers) {
    if (!cfg.prompt_cache_scope.has_value()) {
      continue;
    }
    std::string norm = pike::ToLowerAscii(*cfg.prompt_cache_scope);
    if (settings_codec::OneOf(norm, {"prefix", "session", "off"})) {
      cfg.prompt_cache_scope = std::move(norm);
    } else {
      EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
               "invalid " + std::string{scope_label} +
                   " config.json key 'providers." + pname +
                   ".prompt_cache_scope': expected 'prefix', 'session', or "
                   "'off'");
      cfg.prompt_cache_scope.reset();
    }
  }
  SanitizeSettings(out);
  return out;
}

std::optional<glz::generic> ReadConfigJsonObject(
    const std::string& path, std::string_view scope_label,
    std::vector<ResourceDiagnostic>& diagnostics) {
  std::error_code ec_fs;
  if (path.empty() || !fs::exists(fs::path{path}, ec_fs) || ec_fs) {
    return std::nullopt;
  }
  std::string read_err;
  const auto content = detail::ReadTextFile(path, read_err, /*strip_bom=*/true);
  if (!content.has_value()) {
    EmitDiag(diagnostics, DiagnosticSeverity::kError, path,
             "failed to read " + std::string{scope_label} +
                 " config.json: " + read_err);
    return std::nullopt;
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, *content); ec) {
    EmitDiag(diagnostics, DiagnosticSeverity::kError, path,
             "failed to parse " + std::string{scope_label} +
                 " config.json: " + glz::format_error(ec, *content));
    return std::nullopt;
  }
  if (!parsed.is_object()) {
    EmitDiag(diagnostics, DiagnosticSeverity::kError, path,
             "invalid " + std::string{scope_label} +
                 " config.json: expected a JSON object");
    return std::nullopt;
  }
  return parsed;
}

void DeepMergeJsonObject(glz::generic::object_t& base,
                         const glz::generic::object_t& overrides) {
  for (const auto& [key, val] : overrides) {
    if (key == "default_tools" && val.is_array()) {
      const auto& arr = val.get_array();
      const bool all_modifiers =
          !arr.empty() &&
          std::all_of(arr.begin(), arr.end(), [](const glz::generic& item) {
            return item.is_string() && IsToolModifier(item.get_string());
          });
      if (all_modifiers) {
        if (const auto it = base.find(key);
            it != base.end() && it->second.is_array()) {
          auto& base_arr = it->second.get_array();
          base_arr.insert(base_arr.end(), arr.begin(), arr.end());
          continue;
        }
      }
      base[key] = val;
      continue;
    }

    if (const auto it = base.find(key);
        it != base.end() && it->second.is_object() && val.is_object()) {
      DeepMergeJsonObject(it->second.get_object(), val.get_object());
    } else {
      base[key] = val;
    }
  }
}

glz::generic::object_t& EnsureSubObject(glz::generic::object_t& root,
                                        std::string_view key) {
  const auto it = root.find(key);
  if (it == root.end() || !it->second.is_object()) {
    root[std::string{key}] = glz::generic::object_t{};
  }
  return root[std::string{key}].get_object();
}

template <typename T>
glz::generic ToJsonValue(const T& v) {
  if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool>) {
    return static_cast<double>(v);
  } else {
    return v;
  }
}

pike::Result<glz::generic> SerializeProviderEndpointToJson(
    const ProviderEndpointConfig& cfg) {
  settings_codec::ProviderEndpointWriteWire wire{};
  if (!cfg.protocol.empty()) {
    wire.protocol = cfg.protocol;
  }
  if (!cfg.base_url.empty()) {
    wire.base_url = cfg.base_url;
  }
  if (!cfg.api_key_env.empty()) {
    wire.api_key_env = cfg.api_key_env;
  }
  if (!cfg.extra_headers.empty()) {
    wire.extra_headers = cfg.extra_headers;
  }
  if (cfg.prompt_cache_scope.has_value() && !cfg.prompt_cache_scope->empty()) {
    wire.prompt_cache_scope = cfg.prompt_cache_scope;
  }
  if (!cfg.models.empty()) {
    wire.models = cfg.models;
  }
  std::string encoded;
  if (pike::json::Write<pike::json::kSkipNullOpts>(wire, encoded)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize provider endpoint config");
  }
  glz::generic parsed{};
  if (glz::read_json(parsed, encoded) || !parsed.is_object()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to convert serialized provider endpoint config "
                      "to JSON object");
  }
  return parsed;
}

void ApplyTuiPatchToJsonObject(glz::generic::object_t& root,
                               const UserSettingsPatch& patch) {
  auto tui = [&]() -> glz::generic::object_t& {
    return EnsureSubObject(root, "tui");
  };
  auto set_tui = [&](std::string_view key, const auto& opt) {
    if (opt.has_value()) {
      tui()[std::string{key}] = ToJsonValue(*opt);
    }
  };
  auto set_tui_sub = [&](std::string_view sub, std::string_view key,
                         const auto& opt) {
    if (opt.has_value()) {
      EnsureSubObject(tui(), sub)[std::string{key}] = ToJsonValue(*opt);
    }
  };

  set_tui("default_provider", patch.default_provider);
  set_tui("theme", patch.theme);
  if (!patch.model_thinking_levels.empty()) {
    auto& mtl = EnsureSubObject(tui(), "model_thinking_levels");
    for (const auto& [k, maybe_level] : patch.model_thinking_levels) {
      if (maybe_level.has_value()) {
        mtl[k] = *maybe_level;
      } else {
        mtl.erase(k);
      }
    }
    if (mtl.empty()) {
      tui().erase("model_thinking_levels");
    }
  }
  set_tui("show_cache_miss_notices", patch.show_cache_miss_notices);
  if (patch.quiet_startup.has_value()) {
    if (*patch.quiet_startup == "true") {
      tui()["quiet_startup"] = true;
    } else if (*patch.quiet_startup == "false") {
      tui()["quiet_startup"] = false;
    } else {
      tui()["quiet_startup"] = *patch.quiet_startup;
    }
  }
  set_tui("double_escape_action", patch.double_escape_action);
  set_tui("tree_filter_mode", patch.tree_filter_mode);
  set_tui("enable_skill_commands", patch.enable_skill_commands);
  set_tui("mode", patch.tui_mode);
  set_tui("fullscreen_exit_output", patch.fullscreen_exit_output);
  set_tui("fullscreen_scrollbar", patch.fullscreen_scrollbar);
  set_tui("fullscreen_copy_on_select", patch.fullscreen_copy_on_select);
  if (patch.fullscreen_wheel_scroll_lines.has_value()) {
    const std::string_view raw = *patch.fullscreen_wheel_scroll_lines;
    int v = 0;
    const auto [ptr, ec] =
        std::from_chars(raw.data(), raw.data() + raw.size(), v);
    if (raw != "auto" && ec == std::errc{} && ptr == raw.data() + raw.size() &&
        v >= 1 && v <= 100) {
      tui()["fullscreen_wheel_scroll_lines"] = static_cast<double>(v);
    } else {
      tui()["fullscreen_wheel_scroll_lines"] = std::string{raw};
    }
  }
  set_tui("hide_thinking_block", patch.hide_thinking_block);
  set_tui("editor_padding_x", patch.editor_padding_x);
  set_tui("output_pad", patch.output_pad);
  set_tui("autocomplete_max_visible", patch.autocomplete_max_visible);
  set_tui("show_hardware_cursor", patch.show_hardware_cursor);
  set_tui_sub("terminal", "show_images", patch.show_images);
  set_tui_sub("terminal", "image_width_cells", patch.image_width_cells);
  set_tui_sub("terminal", "clear_on_shrink", patch.clear_on_shrink);
  set_tui_sub("terminal", "show_terminal_progress",
              patch.show_terminal_progress);
  set_tui_sub("images", "auto_resize", patch.auto_resize_images);
  set_tui_sub("images", "block_images", patch.block_images);
  set_tui_sub("markdown", "mermaid", patch.markdown_mermaid);
}

pike::Status ApplyPatchToJsonObject(glz::generic::object_t& root,
                                    const UserSettingsPatch& patch) {
  auto set_opt = [](glz::generic::object_t& obj, std::string_view key,
                    const auto& opt) {
    if (opt.has_value()) {
      obj[std::string{key}] = ToJsonValue(*opt);
    }
  };
  auto set_sub_opt = [](glz::generic::object_t& obj, std::string_view sub,
                        std::string_view key, const auto& opt) {
    if (opt.has_value()) {
      EnsureSubObject(obj, sub)[std::string{key}] = ToJsonValue(*opt);
    }
  };

  if (patch.clear_default_model) {
    root.erase("default_model");
  } else {
    set_opt(root, "default_model", patch.default_model);
  }
  set_opt(root, "default_thinking", patch.default_thinking);
  if (patch.http_idle_timeout_ms.has_value()) {
    if (*patch.http_idle_timeout_ms == 0) {
      root["http_idle_timeout_ms"] = std::string{"disabled"};
    } else {
      root["http_idle_timeout_ms"] =
          static_cast<double>(*patch.http_idle_timeout_ms);
    }
  }
  if (patch.default_project_trust.has_value()) {
    root["default_project_trust"] =
        std::string{DefaultProjectTrustName(*patch.default_project_trust)};
  }
  if (patch.steering_mode.has_value()) {
    root["steering_mode"] =
        std::string{QueueDeliveryModeName(*patch.steering_mode)};
  }
  if (patch.follow_up_mode.has_value()) {
    root["follow_up_mode"] =
        std::string{QueueDeliveryModeName(*patch.follow_up_mode)};
  }
  set_sub_opt(root, "compaction", "enabled", patch.auto_compaction_enabled);
  set_sub_opt(root, "retry", "enabled", patch.auto_retry_enabled);
  if (patch.clear_enabled_models) {
    root.erase("enabled_models");
  } else if (patch.enabled_models.has_value()) {
    glz::generic::array_t arr;
    arr.reserve(patch.enabled_models->size());
    for (const std::string& m : *patch.enabled_models) {
      arr.emplace_back(m);
    }
    root["enabled_models"].data = std::move(arr);
  }
  if (!patch.providers.empty()) {
    const auto it = root.find("providers");
    const bool had = (it != root.end() && it->second.is_object());
    const bool has_upsert = std::any_of(
        patch.providers.begin(), patch.providers.end(), [](const auto& kv) {
          return !kv.first.empty() && kv.second.has_value();
        });
    if (had || has_upsert) {
      auto& providers = EnsureSubObject(root, "providers");
      for (const auto& [name, maybe_cfg] : patch.providers) {
        if (name.empty()) {
          continue;
        }
        if (maybe_cfg.has_value()) {
          PIKE_ASSIGN_OR_RETURN(glz::generic ep,
                                SerializeProviderEndpointToJson(*maybe_cfg));
          providers[name] = std::move(ep);
        } else {
          providers.erase(name);
        }
      }
      if (providers.empty()) {
        root.erase("providers");
      }
    }
  }

  ApplyTuiPatchToJsonObject(root, patch);
  return pike::Ok();
}

}  // namespace

std::string_view DefaultProjectTrustName(DefaultProjectTrust trust) noexcept {
  switch (trust) {
    case DefaultProjectTrust::kAsk:
      return "ask";
    case DefaultProjectTrust::kAlways:
      return "always";
    case DefaultProjectTrust::kNever:
      return "never";
  }
  return "ask";
}

std::optional<DefaultProjectTrust> ParseDefaultProjectTrust(
    std::string_view value) noexcept {
  if (value == "ask") {
    return DefaultProjectTrust::kAsk;
  }
  if (value == "always") {
    return DefaultProjectTrust::kAlways;
  }
  if (value == "never") {
    return DefaultProjectTrust::kNever;
  }
  return std::nullopt;
}

std::string_view QueueDeliveryModeName(QueueDeliveryMode mode) noexcept {
  switch (mode) {
    case QueueDeliveryMode::kOneAtATime:
      return "one_at_a_time";
    case QueueDeliveryMode::kAll:
      return "all";
  }
  return "one_at_a_time";
}

std::optional<QueueDeliveryMode> ParseQueueDeliveryMode(
    std::string_view value) noexcept {
  if (value == "all") {
    return QueueDeliveryMode::kAll;
  }
  if (value == "one_at_a_time") {
    return QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

bool IsToolModifier(std::string_view entry) noexcept {
  const std::string_view trimmed = detail::TrimAscii(entry);
  return trimmed.size() > 1 &&
         (trimmed.front() == '+' || trimmed.front() == '-');
}

std::vector<std::string> ApplyToolModifiers(
    const std::vector<std::string>& base,
    const std::vector<std::string>& entries) {
  std::vector<std::string> result;
  std::set<std::string> seen;
  for (const std::string& b : base) {
    const std::string_view t = detail::TrimAscii(b);
    if (!t.empty() && seen.insert(std::string{t}).second) {
      result.emplace_back(t);
    }
  }
  for (const std::string& raw : entries) {
    const std::string_view trimmed = detail::TrimAscii(raw);
    if (!IsToolModifier(trimmed)) {
      continue;
    }
    const char op = trimmed.front();
    const std::string name{detail::TrimAscii(trimmed.substr(1))};
    if (name.empty()) {
      continue;
    }
    if (op == '+') {
      if (seen.insert(name).second) {
        result.push_back(name);
      }
    } else if (op == '-') {
      if (seen.erase(name) > 0) {
        result.erase(std::remove(result.begin(), result.end(), name),
                     result.end());
      }
    }
  }
  return result;
}

LoadedSettings LoadSettings(std::string_view cwd, std::string_view config_dir,
                            bool project_trusted) {
  LoadedSettings out;
  const std::string resolved_cwd = ResolvePath(cwd);
  out.user_path =
      config_dir.empty() ? std::string{} : UserConfigPath(config_dir);
  out.project_path = ProjectConfigPath(resolved_cwd);

  glz::generic merged_obj = glz::generic::object_t{};

  if (auto user_json =
          ReadConfigJsonObject(out.user_path, "user", out.diagnostics)) {
    ValidateConfigTreeKeys(user_json->get_object(), out.user_path, "user",
                           out.diagnostics);
    out.user = DecodeSettings(user_json->get_object(), out.user_path, "user",
                              out.diagnostics);
    merged_obj = std::move(*user_json);
  }

  if (project_trusted) {
    if (auto proj_json = ReadConfigJsonObject(out.project_path, "project",
                                              out.diagnostics)) {
      out.project_loaded = true;
      ValidateConfigTreeKeys(proj_json->get_object(), out.project_path,
                             "project", out.diagnostics);
      out.project = DecodeSettings(proj_json->get_object(), out.project_path,
                                   "project", out.diagnostics);

      auto& proj_map = proj_json->get_object();
      for (std::string_view global_key : kGlobalOnlyKeys) {
        proj_map.erase(std::string{global_key});
      }
      DeepMergeJsonObject(merged_obj.get_object(), proj_map);
    }
  }

  if (!out.project_loaded) {
    out.merged = out.user;
    return out;
  }

  std::vector<ResourceDiagnostic> merged_ignored_diags;
  out.merged = DecodeSettings(merged_obj.get_object(), "", "merged",
                              merged_ignored_diags);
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
  const fs::path target{config_path};

  glz::generic root = glz::generic::object_t{};
  if (fs::exists(target, ec) && !ec) {
    std::string read_err;
    const auto content =
        detail::ReadTextFile(config_path, read_err, /*strip_bom=*/true);
    if (!content.has_value()) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to read config.json: " + read_err);
    }
    if (!detail::TrimAscii(*content).empty()) {
      if (const auto parse_ec = glz::read_json(root, *content); parse_ec) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          "failed to parse existing config.json: " +
                              glz::format_error(parse_ec, *content));
      }
      if (!root.is_object()) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          "invalid existing config.json: expected JSON object");
      }
    }
  }

  PIKE_TRY(ApplyPatchToJsonObject(root.get_object(), patch));

  const fs::path parent = target.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create config directory: " + ec.message());
    }
  }

  std::string serialized;
  if (pike::json::Write<glz::opts{.prettify = true}>(root, serialized)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize config.json");
  }
  serialized.push_back('\n');

  return pike::WriteFileAtomically(
      config_path, serialized,
      {.mode = 0644, .fsync = false, .label = "config.json"});
}

}  // namespace pike::config
