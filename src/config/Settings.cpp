#include "pike/config/Settings.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr auto kGlobalOnlyKeys = std::to_array<std::string_view>({
    "default_project_trust",
});

constexpr auto kSettingsKeys = std::to_array<std::string_view>({
    "default_model",
    "default_thinking",
    "default_tools",
    "enabled_models",
    "providers",
    "compaction",
    "retry",
    "tui",
    "skill_dirs",
    "prompt_dirs",
    "theme_dirs",
    "default_project_trust",
    "steering_mode",
    "follow_up_mode",
    "http_proxy",
    "http_idle_timeout_ms",
});

constexpr auto kProviderEndpointKeys = std::to_array<std::string_view>({
    "protocol",
    "base_url",
    "api_key_env",
    "extra_headers",
    "prompt_cache_scope",
    "models",
});

constexpr auto kDeclaredModelKeys = std::to_array<std::string_view>({
    "id",
    "name",
    "context_window",
    "max_output_tokens",
    "input_modalities",
    "reasoning_levels",
    "pricing",
});

constexpr auto kDeclaredModelPricingKeys = std::to_array<std::string_view>({
    "input_per_million",
    "output_per_million",
    "cache_read_per_million",
    "cache_write_per_million",
    "cache_write_1h_per_million",
});

constexpr auto kCompactionSettingsKeys = std::to_array<std::string_view>({
    "enabled",
    "reserve_tokens",
    "keep_recent_tokens",
    "model_overrides",
});

constexpr auto kCompactionModelOverrideKeys = std::to_array<std::string_view>({
    "reserve_tokens",
    "keep_recent_tokens",
});

constexpr auto kRetrySettingsKeys = std::to_array<std::string_view>({
    "enabled",
    "max_retries",
    "base_delay_ms",
    "max_agent_delay_ms",
});

constexpr auto kTuiSettingsKeys = std::to_array<std::string_view>({
    "default_provider",
    "model_thinking_levels",
    "theme",
    "mode",
    "quiet_startup",
    "hide_thinking_block",
    "show_cache_miss_notices",
    "enable_skill_commands",
    "external_editor",
    "double_escape_action",
    "tree_filter_mode",
    "editor_padding_x",
    "output_pad",
    "autocomplete_max_visible",
    "show_hardware_cursor",
    "fullscreen_exit_output",
    "fullscreen_scrollbar",
    "fullscreen_copy_on_select",
    "fullscreen_wheel_scroll_lines",
    "branch_summary",
    "terminal",
    "images",
    "markdown",
});

constexpr auto kBranchSummarySettingsKeys = std::to_array<std::string_view>({
    "reserve_tokens",
    "skip_prompt",
});

constexpr auto kTerminalSettingsKeys = std::to_array<std::string_view>({
    "show_images",
    "image_width_cells",
    "clear_on_shrink",
    "show_terminal_progress",
    "hyperlinks",
    "images",
    "true_color",
});

constexpr auto kImageSettingsKeys = std::to_array<std::string_view>({
    "auto_resize",
    "block_images",
});

constexpr auto kMarkdownSettingsKeys = std::to_array<std::string_view>({
    "code_block_indent",
    "mermaid",
});

bool SettingsOneOf(std::string_view v,
                   std::initializer_list<std::string_view> allowed) noexcept {
  return std::find(allowed.begin(), allowed.end(), v) != allowed.end();
}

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

struct SettingsDecodeContext {
  const std::string& path;
  std::string_view scope_label;
  std::vector<ResourceDiagnostic>& diagnostics;

  void WarnInvalid(std::string_view full_key, std::string_view reason) const {
    EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
             "invalid " + std::string{scope_label} + " config.json key '" +
                 std::string{full_key} + "': " + std::string{reason});
  }
};

void CheckUnknownKeys(const pike::json::Object& obj,
                      std::span<const std::string_view> known_keys,
                      const std::string& path, std::string_view scope_label,
                      std::vector<ResourceDiagnostic>& diagnostics,
                      std::string_view prefix = {}) {
  for (const auto& [key, val] : obj) {
    (void)val;
    if (prefix.empty() && key == "$schema") {
      continue;
    }
    if (std::ranges::find(known_keys, key) == known_keys.end()) {
      const std::string full_key =
          prefix.empty() ? key : (std::string{prefix} + "." + key);
      EmitDiag(diagnostics, DiagnosticSeverity::kWarning, path,
               "unknown " + std::string{scope_label} + " config.json key '" +
                   full_key + "' (ignored)");
    }
  }
}

void CheckSubObjectKeys(const pike::json::Object& parent,
                        std::string_view field,
                        std::span<const std::string_view> known_keys,
                        const std::string& path, std::string_view scope_label,
                        std::vector<ResourceDiagnostic>& diagnostics,
                        std::string_view prefix = {}) {
  const auto it = parent.find(field);
  if (it == parent.end()) {
    return;
  }
  const auto* sub = it->second.AsObject();
  if (sub == nullptr) {
    return;
  }
  const std::string full_key =
      prefix.empty() ? std::string{field}
                     : (std::string{prefix} + "." + std::string{field});
  CheckUnknownKeys(*sub, known_keys, path, scope_label, diagnostics, full_key);
}

void ValidateConfigTreeKeys(const pike::json::Object& obj,
                            const std::string& path,
                            std::string_view scope_label,
                            std::vector<ResourceDiagnostic>& diagnostics) {
  CheckUnknownKeys(obj, kSettingsKeys, path, scope_label, diagnostics);

  if (const auto it = obj.find("providers"); it != obj.end()) {
    if (const auto* providers_obj = it->second.AsObject()) {
      for (const auto& [pname, pval] : *providers_obj) {
        const auto* pobj = pval.AsObject();
        if (pobj == nullptr) {
          continue;
        }
        const std::string p_prefix = "providers." + pname;
        CheckUnknownKeys(*pobj, kProviderEndpointKeys, path, scope_label,
                         diagnostics, p_prefix);
        if (const auto mit = pobj->find("models"); mit != pobj->end()) {
          if (const auto* arr = mit->second.AsArray()) {
            for (std::size_t i = 0; i < arr->size(); ++i) {
              const auto* mobj = (*arr)[i].AsObject();
              if (mobj == nullptr) {
                continue;
              }
              const std::string m_prefix =
                  p_prefix + ".models[" + std::to_string(i) + "]";
              CheckUnknownKeys(*mobj, kDeclaredModelKeys, path, scope_label,
                               diagnostics, m_prefix);
              CheckSubObjectKeys(*mobj, "pricing", kDeclaredModelPricingKeys,
                                 path, scope_label, diagnostics, m_prefix);
            }
          }
        }
      }
    }
  }

  CheckSubObjectKeys(obj, "compaction", kCompactionSettingsKeys, path,
                     scope_label, diagnostics);
  if (const auto cit = obj.find("compaction"); cit != obj.end()) {
    if (const auto* cobj = cit->second.AsObject()) {
      if (const auto oit = cobj->find("model_overrides"); oit != cobj->end()) {
        if (const auto* oobj = oit->second.AsObject()) {
          for (const auto& [model_key, mval] : *oobj) {
            const auto* mobj = mval.AsObject();
            if (mobj == nullptr) {
              continue;
            }
            CheckUnknownKeys(*mobj, kCompactionModelOverrideKeys, path,
                             scope_label, diagnostics,
                             "compaction.model_overrides." + model_key);
          }
        }
      }
    }
  }
  CheckSubObjectKeys(obj, "retry", kRetrySettingsKeys, path, scope_label,
                     diagnostics);

  if (const auto it = obj.find("tui"); it != obj.end()) {
    if (const auto* tobj = it->second.AsObject()) {
      CheckUnknownKeys(*tobj, kTuiSettingsKeys, path, scope_label, diagnostics,
                       "tui");
      CheckSubObjectKeys(*tobj, "branch_summary", kBranchSummarySettingsKeys,
                         path, scope_label, diagnostics, "tui");
      CheckSubObjectKeys(*tobj, "terminal", kTerminalSettingsKeys, path,
                         scope_label, diagnostics, "tui");
      CheckSubObjectKeys(*tobj, "images", kImageSettingsKeys, path, scope_label,
                         diagnostics, "tui");
      CheckSubObjectKeys(*tobj, "markdown", kMarkdownSettingsKeys, path,
                         scope_label, diagnostics, "tui");
    }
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

template <typename IntT>
bool DecodeNonNegField(const pike::json::Value& val, IntT& dst) noexcept {
  if (!val.IsNumber()) {
    return false;
  }
  if (const auto u = val.AsUint64()) {
    if constexpr (sizeof(IntT) < sizeof(std::uint64_t)) {
      constexpr std::uint64_t kMax =
          static_cast<std::uint64_t>(std::numeric_limits<IntT>::max());
      dst =
          *u >= kMax ? std::numeric_limits<IntT>::max() : static_cast<IntT>(*u);
    } else {
      dst = static_cast<IntT>(*u);
    }
    return true;
  }
  if (const auto d = val.AsDouble()) {
    if (std::isfinite(*d) && *d >= 0.0) {
      constexpr double kMax =
          static_cast<double>(std::numeric_limits<IntT>::max());
      dst =
          *d >= kMax ? std::numeric_limits<IntT>::max() : static_cast<IntT>(*d);
    }
    return true;
  }
  return false;
}

std::optional<std::string> DecodeBoolOrString(const pike::json::Value& val) {
  if (const auto b = val.AsBool()) {
    return *b ? std::string{"true"} : std::string{"false"};
  }
  if (const auto* s = val.AsString()) {
    return *s;
  }
  return std::nullopt;
}

bool DecodeOptString(const pike::json::Value& val,
                     std::optional<std::string>& dst) {
  if (val.IsNull()) {
    dst.reset();
    return true;
  }
  if (const auto* s = val.AsString()) {
    dst = *s;
    return true;
  }
  return false;
}

bool DecodeOptBool(const pike::json::Value& val, std::optional<bool>& dst) {
  if (val.IsNull()) {
    dst.reset();
    return true;
  }
  if (const auto b = val.AsBool()) {
    dst = b;
    return true;
  }
  return false;
}

bool DecodeOptDouble(const pike::json::Value& val, std::optional<double>& dst) {
  if (val.IsNull()) {
    dst.reset();
    return true;
  }
  if (const auto d = val.AsDouble()) {
    dst = d;
    return true;
  }
  return false;
}

bool DecodeOptSizeT(const pike::json::Value& val,
                    std::optional<std::size_t>& dst) {
  if (val.IsNull()) {
    dst.reset();
    return true;
  }
  if (const auto u = val.AsUint64()) {
    if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
      if (*u >
          static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return false;
      }
    }
    dst = static_cast<std::size_t>(*u);
    return true;
  }
  return false;
}

bool DecodeStringArray(const pike::json::Value& val,
                       std::vector<std::string>& dst) {
  const auto* arr = val.AsArray();
  if (arr == nullptr) {
    return false;
  }
  std::vector<std::string> parsed;
  parsed.reserve(arr->size());
  for (const pike::json::Value& elem : *arr) {
    const auto* s = elem.AsString();
    if (s == nullptr) {
      return false;
    }
    parsed.push_back(*s);
  }
  dst = std::move(parsed);
  return true;
}

bool DecodeOptStringArray(const pike::json::Value& val,
                          std::optional<std::vector<std::string>>& dst) {
  if (val.IsNull()) {
    dst.reset();
    return true;
  }
  std::vector<std::string> parsed;
  if (!DecodeStringArray(val, parsed)) {
    return false;
  }
  dst = std::move(parsed);
  return true;
}

bool DecodeStringMap(const pike::json::Value& val,
                     std::map<std::string, std::string>& dst) {
  const auto* obj = val.AsObject();
  if (obj == nullptr) {
    return false;
  }
  std::map<std::string, std::string> parsed;
  for (const auto& [k, v] : *obj) {
    const auto* s = v.AsString();
    if (s == nullptr) {
      return false;
    }
    parsed.insert_or_assign(k, *s);
  }
  dst = std::move(parsed);
  return true;
}

CompactionModelOverride DecodeCompactionModelOverride(
    const pike::json::Object& obj, std::string_view prefix,
    const SettingsDecodeContext& ctx) {
  CompactionModelOverride out{};
  for (const auto& [key, val] : obj) {
    const std::string full_key = std::string{prefix} + "." + key;
    if (key == "reserve_tokens") {
      if (!DecodeOptSizeT(val, out.reserve_tokens)) {
        ctx.WarnInvalid(full_key, "expected non-negative integer or null");
      }
    } else if (key == "keep_recent_tokens") {
      if (!DecodeOptSizeT(val, out.keep_recent_tokens)) {
        ctx.WarnInvalid(full_key, "expected non-negative integer or null");
      }
    }
  }
  return out;
}

CompactionSettings DecodeCompactionSettings(const pike::json::Object& obj,
                                            const SettingsDecodeContext& ctx) {
  CompactionSettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "enabled") {
      if (const auto b = val.AsBool()) {
        out.enabled = *b;
      } else {
        ctx.WarnInvalid("compaction.enabled", "expected boolean");
      }
    } else if (key == "reserve_tokens") {
      if (!DecodeNonNegField(val, out.reserve_tokens)) {
        ctx.WarnInvalid("compaction.reserve_tokens", "expected number");
      }
    } else if (key == "keep_recent_tokens") {
      if (!DecodeNonNegField(val, out.keep_recent_tokens)) {
        ctx.WarnInvalid("compaction.keep_recent_tokens", "expected number");
      }
    } else if (key == "model_overrides") {
      const auto* overrides_obj = val.AsObject();
      if (overrides_obj == nullptr) {
        ctx.WarnInvalid("compaction.model_overrides", "expected a JSON object");
        continue;
      }
      for (const auto& [model_key, entry_val] : *overrides_obj) {
        const std::string entry_prefix =
            "compaction.model_overrides." + model_key;
        const auto* entry_obj = entry_val.AsObject();
        if (entry_obj == nullptr) {
          ctx.WarnInvalid(entry_prefix, "expected a JSON object");
          continue;
        }
        CompactionModelOverride parsed =
            DecodeCompactionModelOverride(*entry_obj, entry_prefix, ctx);
        if (parsed.reserve_tokens.has_value() ||
            parsed.keep_recent_tokens.has_value()) {
          out.model_overrides.insert_or_assign(model_key, parsed);
        }
      }
    }
  }
  return out;
}

RetrySettings DecodeRetrySettings(const pike::json::Object& obj,
                                  const SettingsDecodeContext& ctx) {
  RetrySettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "enabled") {
      if (const auto b = val.AsBool()) {
        out.enabled = *b;
      } else {
        ctx.WarnInvalid("retry.enabled", "expected boolean");
      }
    } else if (key == "max_retries") {
      if (!DecodeNonNegField(val, out.max_retries)) {
        ctx.WarnInvalid("retry.max_retries", "expected number");
      }
    } else if (key == "base_delay_ms") {
      if (!DecodeNonNegField(val, out.base_delay_ms)) {
        ctx.WarnInvalid("retry.base_delay_ms", "expected number");
      }
    } else if (key == "max_agent_delay_ms") {
      if (!DecodeNonNegField(val, out.max_agent_delay_ms)) {
        ctx.WarnInvalid("retry.max_agent_delay_ms", "expected number");
      }
    }
  }
  return out;
}

BranchSummarySettings DecodeBranchSummarySettings(
    const pike::json::Object& obj, const SettingsDecodeContext& ctx) {
  BranchSummarySettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "reserve_tokens") {
      if (!DecodeNonNegField(val, out.reserve_tokens)) {
        ctx.WarnInvalid("tui.branch_summary.reserve_tokens", "expected number");
      }
    } else if (key == "skip_prompt") {
      if (const auto b = val.AsBool()) {
        out.skip_prompt = *b;
      } else {
        ctx.WarnInvalid("tui.branch_summary.skip_prompt", "expected boolean");
      }
    }
  }
  return out;
}

TerminalSettings DecodeTerminalSettings(const pike::json::Object& obj,
                                        const SettingsDecodeContext& ctx) {
  TerminalSettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "show_images") {
      if (const auto b = val.AsBool()) {
        out.show_images = *b;
      } else {
        ctx.WarnInvalid("tui.terminal.show_images", "expected boolean");
      }
    } else if (key == "image_width_cells") {
      if (!DecodeNonNegField(val, out.image_width_cells)) {
        ctx.WarnInvalid("tui.terminal.image_width_cells", "expected number");
      }
    } else if (key == "clear_on_shrink") {
      if (const auto b = val.AsBool()) {
        out.clear_on_shrink = *b;
      } else {
        ctx.WarnInvalid("tui.terminal.clear_on_shrink", "expected boolean");
      }
    } else if (key == "show_terminal_progress") {
      if (const auto b = val.AsBool()) {
        out.show_terminal_progress = *b;
      } else {
        ctx.WarnInvalid("tui.terminal.show_terminal_progress",
                        "expected boolean");
      }
    } else if (key == "hyperlinks") {
      if (auto norm = DecodeBoolOrString(val)) {
        if (SettingsOneOf(*norm, {"auto", "true", "false"})) {
          out.hyperlinks = std::move(*norm);
        }
      } else {
        ctx.WarnInvalid("tui.terminal.hyperlinks",
                        "expected boolean or string");
      }
    } else if (key == "images") {
      if (auto norm = DecodeBoolOrString(val)) {
        if (SettingsOneOf(*norm, {"kitty", "iterm2", "auto", "false"})) {
          out.images = std::move(*norm);
        }
      } else {
        ctx.WarnInvalid("tui.terminal.images", "expected boolean or string");
      }
    } else if (key == "true_color") {
      if (auto norm = DecodeBoolOrString(val)) {
        if (SettingsOneOf(*norm, {"auto", "true", "false"})) {
          out.true_color = std::move(*norm);
        }
      } else {
        ctx.WarnInvalid("tui.terminal.true_color",
                        "expected boolean or string");
      }
    }
  }
  return out;
}

ImageSettings DecodeImageSettings(const pike::json::Object& obj,
                                  const SettingsDecodeContext& ctx) {
  ImageSettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "auto_resize") {
      if (const auto b = val.AsBool()) {
        out.auto_resize = *b;
      } else {
        ctx.WarnInvalid("tui.images.auto_resize", "expected boolean");
      }
    } else if (key == "block_images") {
      if (const auto b = val.AsBool()) {
        out.block_images = *b;
      } else {
        ctx.WarnInvalid("tui.images.block_images", "expected boolean");
      }
    }
  }
  return out;
}

MarkdownSettings DecodeMarkdownSettings(const pike::json::Object& obj,
                                        const SettingsDecodeContext& ctx) {
  MarkdownSettings out{};
  for (const auto& [key, val] : obj) {
    if (key == "code_block_indent") {
      if (const auto* s = val.AsString()) {
        out.code_block_indent = *s;
      } else {
        ctx.WarnInvalid("tui.markdown.code_block_indent", "expected string");
      }
    } else if (key == "mermaid") {
      if (const auto* s = val.AsString()) {
        if (SettingsOneOf(*s, {"off", "final", "streaming"})) {
          out.mermaid = *s;
        }
      } else {
        ctx.WarnInvalid("tui.markdown.mermaid", "expected string");
      }
    }
  }
  return out;
}

void DecodeTuiBoolField(const pike::json::Value& val, std::string_view full_key,
                        bool& dst, const SettingsDecodeContext& ctx) {
  if (const auto b = val.AsBool()) {
    dst = *b;
  } else {
    ctx.WarnInvalid(full_key, "expected boolean");
  }
}

void DecodeTuiEnumField(const pike::json::Value& val, std::string_view full_key,
                        std::initializer_list<std::string_view> allowed,
                        std::string& dst, const SettingsDecodeContext& ctx) {
  if (const auto* s = val.AsString()) {
    if (SettingsOneOf(*s, allowed)) {
      dst = *s;
    }
  } else {
    ctx.WarnInvalid(full_key, "expected string");
  }
}

void DecodeTuiWheelScrollLines(const pike::json::Value& val, TuiSettings& out,
                               const SettingsDecodeContext& ctx) {
  if (const auto* s = val.AsString()) {
    if (*s == "auto") {
      out.fullscreen_wheel_scroll_lines = "auto";
    }
  } else if (const auto num = val.AsDouble()) {
    if (std::isfinite(*num)) {
      const double clamped = std::clamp(*num, 1.0, 100.0);
      out.fullscreen_wheel_scroll_lines =
          std::to_string(static_cast<int>(clamped));
    }
  } else {
    ctx.WarnInvalid("tui.fullscreen_wheel_scroll_lines",
                    "expected number or string");
  }
}

bool DecodeTuiSubObjectField(std::string_view key, const pike::json::Value& val,
                             TuiSettings& out,
                             const SettingsDecodeContext& ctx) {
  if (key == "branch_summary") {
    if (const auto* sub = val.AsObject()) {
      out.branch_summary = DecodeBranchSummarySettings(*sub, ctx);
    } else {
      ctx.WarnInvalid("tui.branch_summary", "expected a JSON object");
    }
    return true;
  }
  if (key == "terminal") {
    if (const auto* sub = val.AsObject()) {
      out.terminal = DecodeTerminalSettings(*sub, ctx);
    } else {
      ctx.WarnInvalid("tui.terminal", "expected a JSON object");
    }
    return true;
  }
  if (key == "images") {
    if (const auto* sub = val.AsObject()) {
      out.images = DecodeImageSettings(*sub, ctx);
    } else {
      ctx.WarnInvalid("tui.images", "expected a JSON object");
    }
    return true;
  }
  if (key == "markdown") {
    if (const auto* sub = val.AsObject()) {
      out.markdown = DecodeMarkdownSettings(*sub, ctx);
    } else {
      ctx.WarnInvalid("tui.markdown", "expected a JSON object");
    }
    return true;
  }
  return false;
}

bool DecodeTuiDisplayField(std::string_view key, const pike::json::Value& val,
                           TuiSettings& out, const SettingsDecodeContext& ctx) {
  if (key == "mode") {
    DecodeTuiEnumField(val, "tui.mode", {"fullscreen", "regular"}, out.mode,
                       ctx);
    return true;
  }
  if (key == "quiet_startup") {
    if (auto norm = DecodeBoolOrString(val)) {
      if (SettingsOneOf(*norm, {"false", "true", "header"})) {
        out.quiet_startup = std::move(*norm);
      }
    } else {
      ctx.WarnInvalid("tui.quiet_startup", "expected boolean or string");
    }
    return true;
  }
  if (key == "double_escape_action") {
    DecodeTuiEnumField(val, "tui.double_escape_action",
                       {"tree", "fork", "none"}, out.double_escape_action, ctx);
    return true;
  }
  if (key == "tree_filter_mode") {
    DecodeTuiEnumField(
        val, "tui.tree_filter_mode",
        {"default", "no_tools", "user_only", "labeled_only", "all"},
        out.tree_filter_mode, ctx);
    return true;
  }
  if (key == "fullscreen_exit_output") {
    DecodeTuiEnumField(val, "tui.fullscreen_exit_output",
                       {"transcript", "resume_hint"},
                       out.fullscreen_exit_output, ctx);
    return true;
  }
  if (key == "fullscreen_scrollbar") {
    DecodeTuiEnumField(val, "tui.fullscreen_scrollbar",
                       {"auto", "always", "hidden"}, out.fullscreen_scrollbar,
                       ctx);
    return true;
  }
  if (key == "fullscreen_copy_on_select") {
    DecodeTuiBoolField(val, "tui.fullscreen_copy_on_select",
                       out.fullscreen_copy_on_select, ctx);
    return true;
  }
  if (key == "fullscreen_wheel_scroll_lines") {
    DecodeTuiWheelScrollLines(val, out, ctx);
    return true;
  }
  return false;
}

TuiSettings DecodeTuiSettings(const pike::json::Object& obj,
                              const SettingsDecodeContext& ctx) {
  TuiSettings out{};
  for (const auto& [key, val] : obj) {
    if (DecodeTuiSubObjectField(key, val, out, ctx) ||
        DecodeTuiDisplayField(key, val, out, ctx)) {
      continue;
    }
    if (key == "default_provider") {
      if (!DecodeOptString(val, out.default_provider)) {
        ctx.WarnInvalid("tui.default_provider", "expected string or null");
      }
    } else if (key == "model_thinking_levels") {
      if (!DecodeStringMap(val, out.model_thinking_levels)) {
        ctx.WarnInvalid("tui.model_thinking_levels",
                        "expected object of strings");
      }
    } else if (key == "theme") {
      if (!DecodeOptString(val, out.theme)) {
        ctx.WarnInvalid("tui.theme", "expected string or null");
      }
    } else if (key == "hide_thinking_block") {
      DecodeTuiBoolField(val, "tui.hide_thinking_block",
                         out.hide_thinking_block, ctx);
    } else if (key == "show_cache_miss_notices") {
      DecodeTuiBoolField(val, "tui.show_cache_miss_notices",
                         out.show_cache_miss_notices, ctx);
    } else if (key == "enable_skill_commands") {
      DecodeTuiBoolField(val, "tui.enable_skill_commands",
                         out.enable_skill_commands, ctx);
    } else if (key == "external_editor") {
      if (!DecodeOptString(val, out.external_editor)) {
        ctx.WarnInvalid("tui.external_editor", "expected string or null");
      }
    } else if (key == "editor_padding_x") {
      if (!DecodeNonNegField(val, out.editor_padding_x)) {
        ctx.WarnInvalid("tui.editor_padding_x", "expected number");
      }
    } else if (key == "output_pad") {
      if (!DecodeNonNegField(val, out.output_pad)) {
        ctx.WarnInvalid("tui.output_pad", "expected number");
      }
    } else if (key == "autocomplete_max_visible") {
      if (!DecodeNonNegField(val, out.autocomplete_max_visible)) {
        ctx.WarnInvalid("tui.autocomplete_max_visible", "expected number");
      }
    } else if (key == "show_hardware_cursor") {
      if (!DecodeOptBool(val, out.show_hardware_cursor)) {
        ctx.WarnInvalid("tui.show_hardware_cursor", "expected boolean or null");
      }
    }
  }
  return out;
}

DeclaredModelPricingConfig DecodeDeclaredModelPricing(
    const pike::json::Object& obj, std::string_view prefix,
    const SettingsDecodeContext& ctx) {
  DeclaredModelPricingConfig out{};
  for (const auto& [key, val] : obj) {
    const std::string full_key = std::string{prefix} + "." + key;
    if (key == "input_per_million") {
      if (const auto d = val.AsDouble()) {
        out.input_per_million = *d;
      } else {
        ctx.WarnInvalid(full_key, "expected number");
      }
    } else if (key == "output_per_million") {
      if (const auto d = val.AsDouble()) {
        out.output_per_million = *d;
      } else {
        ctx.WarnInvalid(full_key, "expected number");
      }
    } else if (key == "cache_read_per_million") {
      if (const auto d = val.AsDouble()) {
        out.cache_read_per_million = *d;
      } else {
        ctx.WarnInvalid(full_key, "expected number");
      }
    } else if (key == "cache_write_per_million") {
      if (const auto d = val.AsDouble()) {
        out.cache_write_per_million = *d;
      } else {
        ctx.WarnInvalid(full_key, "expected number");
      }
    } else if (key == "cache_write_1h_per_million") {
      if (!DecodeOptDouble(val, out.cache_write_1h_per_million)) {
        ctx.WarnInvalid(full_key, "expected number or null");
      }
    }
  }
  return out;
}

DeclaredModelConfig DecodeDeclaredModel(const pike::json::Object& obj,
                                        std::string_view prefix,
                                        const SettingsDecodeContext& ctx) {
  DeclaredModelConfig out{};
  for (const auto& [key, val] : obj) {
    const std::string full_key = std::string{prefix} + "." + key;
    if (key == "id") {
      if (const auto* s = val.AsString()) {
        out.id = *s;
      } else {
        ctx.WarnInvalid(full_key, "expected string");
      }
    } else if (key == "name") {
      if (const auto* s = val.AsString()) {
        out.name = *s;
      } else {
        ctx.WarnInvalid(full_key, "expected string");
      }
    } else if (key == "context_window") {
      if (const auto n = val.AsInt64()) {
        out.context_window = *n;
      } else {
        ctx.WarnInvalid(full_key, "expected integer");
      }
    } else if (key == "max_output_tokens") {
      if (const auto n = val.AsInt64()) {
        out.max_output_tokens = *n;
      } else {
        ctx.WarnInvalid(full_key, "expected integer");
      }
    } else if (key == "input_modalities") {
      if (!DecodeStringArray(val, out.input_modalities)) {
        ctx.WarnInvalid(full_key, "expected array of strings");
      }
    } else if (key == "reasoning_levels") {
      if (!DecodeOptStringArray(val, out.reasoning_levels)) {
        ctx.WarnInvalid(full_key, "expected array of strings or null");
      }
    } else if (key == "pricing") {
      if (val.IsNull()) {
        out.pricing.reset();
      } else if (const auto* pobj = val.AsObject()) {
        out.pricing = DecodeDeclaredModelPricing(*pobj, full_key, ctx);
      } else {
        ctx.WarnInvalid(full_key, "expected a JSON object or null");
      }
    }
  }
  return out;
}

ProviderEndpointConfig DecodeProviderEndpoint(
    const pike::json::Object& obj, std::string_view prefix,
    const SettingsDecodeContext& ctx) {
  ProviderEndpointConfig out{};
  for (const auto& [key, val] : obj) {
    const std::string full_key = std::string{prefix} + "." + key;
    if (key == "protocol") {
      if (const auto* s = val.AsString()) {
        out.protocol = *s;
      } else {
        ctx.WarnInvalid(full_key, "expected string");
      }
    } else if (key == "base_url") {
      if (const auto* s = val.AsString()) {
        out.base_url = *s;
      } else {
        ctx.WarnInvalid(full_key, "expected string");
      }
    } else if (key == "api_key_env") {
      if (const auto* s = val.AsString()) {
        out.api_key_env = *s;
      } else {
        ctx.WarnInvalid(full_key, "expected string");
      }
    } else if (key == "extra_headers") {
      if (!DecodeStringMap(val, out.extra_headers)) {
        ctx.WarnInvalid(full_key, "expected object of strings");
      }
    } else if (key == "prompt_cache_scope") {
      if (!DecodeOptString(val, out.prompt_cache_scope)) {
        ctx.WarnInvalid(full_key, "expected string or null");
      }
    } else if (key == "models") {
      const auto* arr = val.AsArray();
      if (arr == nullptr) {
        ctx.WarnInvalid(full_key, "expected a JSON array");
        continue;
      }
      out.models.reserve(arr->size());
      for (std::size_t i = 0; i < arr->size(); ++i) {
        const std::string model_prefix =
            full_key + "[" + std::to_string(i) + "]";
        const auto* mobj = (*arr)[i].AsObject();
        if (mobj == nullptr) {
          ctx.WarnInvalid(model_prefix, "expected a JSON object");
          continue;
        }
        out.models.push_back(DecodeDeclaredModel(*mobj, model_prefix, ctx));
      }
    }
  }
  return out;
}

void DecodeProvidersField(const pike::json::Value& val, Settings& out,
                          const SettingsDecodeContext& ctx) {
  const auto* providers_obj = val.AsObject();
  if (providers_obj == nullptr) {
    ctx.WarnInvalid("providers", "expected a JSON object");
    return;
  }
  for (const auto& [pname, pval] : *providers_obj) {
    const std::string p_prefix = "providers." + pname;
    const auto* pobj = pval.AsObject();
    if (pobj == nullptr) {
      ctx.WarnInvalid(p_prefix, "expected a JSON object");
      continue;
    }
    out.providers.insert_or_assign(
        pname, DecodeProviderEndpoint(*pobj, p_prefix, ctx));
  }
}

void DecodeHttpIdleTimeoutMs(const pike::json::Value& val, Settings& out,
                             const SettingsDecodeContext& ctx) {
  if (const auto* s = val.AsString()) {
    if (*s == "disabled") {
      out.http_idle_timeout_ms = 0;
    }
  } else if (val.IsNumber()) {
    if (const auto u = val.AsUint64()) {
      out.http_idle_timeout_ms = u;
    } else if (const auto d = val.AsDouble();
               d.has_value() && std::isfinite(*d) && *d >= 0.0) {
      constexpr double kMax =
          static_cast<double>(std::numeric_limits<std::uint64_t>::max());
      out.http_idle_timeout_ms = *d >= kMax
                                     ? std::numeric_limits<std::uint64_t>::max()
                                     : static_cast<std::uint64_t>(*d);
    }
  } else {
    ctx.WarnInvalid("http_idle_timeout_ms", "expected number or string");
  }
}

bool DecodeTopLevelSubObject(std::string_view key, const pike::json::Value& val,
                             Settings& out, const SettingsDecodeContext& ctx) {
  if (key == "providers") {
    DecodeProvidersField(val, out, ctx);
    return true;
  }
  if (key == "compaction") {
    if (const auto* cobj = val.AsObject()) {
      out.compaction = DecodeCompactionSettings(*cobj, ctx);
    } else {
      ctx.WarnInvalid("compaction", "expected a JSON object");
    }
    return true;
  }
  if (key == "retry") {
    if (const auto* robj = val.AsObject()) {
      out.retry = DecodeRetrySettings(*robj, ctx);
    } else {
      ctx.WarnInvalid("retry", "expected a JSON object");
    }
    return true;
  }
  if (key == "tui") {
    if (const auto* tobj = val.AsObject()) {
      out.tui = DecodeTuiSettings(*tobj, ctx);
    } else {
      ctx.WarnInvalid("tui", "expected a JSON object");
    }
    return true;
  }
  return false;
}

bool DecodeTopLevelPolicyField(std::string_view key,
                               const pike::json::Value& val, Settings& out,
                               const SettingsDecodeContext& ctx) {
  if (key == "default_project_trust") {
    if (const auto* s = val.AsString()) {
      if (const auto p = ParseDefaultProjectTrust(*s)) {
        out.default_project_trust = *p;
      }
    } else {
      ctx.WarnInvalid("default_project_trust", "expected string");
    }
    return true;
  }
  if (key == "steering_mode") {
    if (const auto* s = val.AsString()) {
      if (const auto m = ParseQueueDeliveryMode(*s)) {
        out.steering_mode = *m;
      }
    } else {
      ctx.WarnInvalid("steering_mode", "expected string");
    }
    return true;
  }
  if (key == "follow_up_mode") {
    if (const auto* s = val.AsString()) {
      if (const auto m = ParseQueueDeliveryMode(*s)) {
        out.follow_up_mode = *m;
      }
    } else {
      ctx.WarnInvalid("follow_up_mode", "expected string");
    }
    return true;
  }
  if (key == "http_proxy") {
    if (!DecodeOptString(val, out.http_proxy)) {
      ctx.WarnInvalid("http_proxy", "expected string or null");
    }
    return true;
  }
  if (key == "http_idle_timeout_ms") {
    DecodeHttpIdleTimeoutMs(val, out, ctx);
    return true;
  }
  return false;
}

void NormalizeProviderCacheScopes(Settings& out,
                                  const SettingsDecodeContext& ctx) {
  for (auto& [pname, cfg] : out.providers) {
    if (!cfg.prompt_cache_scope.has_value()) {
      continue;
    }
    std::string norm = pike::ToLowerAscii(*cfg.prompt_cache_scope);
    if (SettingsOneOf(norm, {"prefix", "session", "off"})) {
      cfg.prompt_cache_scope = std::move(norm);
    } else {
      ctx.WarnInvalid("providers." + pname + ".prompt_cache_scope",
                      "expected 'prefix', 'session', or 'off'");
      cfg.prompt_cache_scope.reset();
    }
  }
}

Settings DecodeSettings(const pike::json::Object& obj, const std::string& path,
                        std::string_view scope_label,
                        std::vector<ResourceDiagnostic>& diagnostics) {
  const SettingsDecodeContext ctx{
      .path = path,
      .scope_label = scope_label,
      .diagnostics = diagnostics,
  };
  Settings out{};
  for (const auto& [key, val] : obj) {
    if (DecodeTopLevelSubObject(key, val, out, ctx) ||
        DecodeTopLevelPolicyField(key, val, out, ctx)) {
      continue;
    }
    if (key == "default_model") {
      if (!DecodeOptString(val, out.default_model)) {
        ctx.WarnInvalid("default_model", "expected string or null");
      }
    } else if (key == "default_thinking") {
      if (!DecodeOptString(val, out.default_thinking)) {
        ctx.WarnInvalid("default_thinking", "expected string or null");
      }
    } else if (key == "default_tools") {
      if (!DecodeOptStringArray(val, out.default_tools)) {
        ctx.WarnInvalid("default_tools", "expected array of strings or null");
      }
    } else if (key == "enabled_models") {
      if (!DecodeStringArray(val, out.enabled_models)) {
        ctx.WarnInvalid("enabled_models", "expected array of strings");
      }
    } else if (key == "skill_dirs") {
      if (!DecodeStringArray(val, out.skill_dirs)) {
        ctx.WarnInvalid("skill_dirs", "expected array of strings");
      }
    } else if (key == "prompt_dirs") {
      if (!DecodeStringArray(val, out.prompt_dirs)) {
        ctx.WarnInvalid("prompt_dirs", "expected array of strings");
      }
    } else if (key == "theme_dirs") {
      if (!DecodeStringArray(val, out.theme_dirs)) {
        ctx.WarnInvalid("theme_dirs", "expected array of strings");
      }
    }
  }
  NormalizeProviderCacheScopes(out, ctx);
  SanitizeSettings(out);
  return out;
}

std::optional<pike::json::Value> ReadConfigJsonObject(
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
  auto parsed = pike::json::Parse(*content);
  if (!parsed.has_value()) {
    EmitDiag(diagnostics, DiagnosticSeverity::kError, path,
             "failed to parse " + std::string{scope_label} +
                 " config.json: " + parsed.error().message);
    return std::nullopt;
  }
  if (!parsed->IsObject()) {
    EmitDiag(diagnostics, DiagnosticSeverity::kError, path,
             "invalid " + std::string{scope_label} +
                 " config.json: expected a JSON object");
    return std::nullopt;
  }
  return std::move(*parsed);
}

void DeepMergeJsonObject(pike::json::Object& base,
                         const pike::json::Object& overrides) {
  for (const auto& [key, val] : overrides) {
    if (key == "default_tools") {
      if (const auto* arr = val.AsArray()) {
        const bool all_modifiers =
            !arr->empty() && std::all_of(arr->begin(), arr->end(),
                                         [](const pike::json::Value& item) {
                                           const auto* s = item.AsString();
                                           return s != nullptr &&
                                                  IsToolModifier(*s);
                                         });
        if (all_modifiers) {
          if (const auto it = base.find(key); it != base.end()) {
            if (auto* base_arr = it->second.AsArray()) {
              base_arr->insert(base_arr->end(), arr->begin(), arr->end());
              continue;
            }
          }
        }
        base[key] = val;
        continue;
      }
    }

    if (const auto it = base.find(key); it != base.end()) {
      auto* base_obj = it->second.AsObject();
      const auto* over_obj = val.AsObject();
      if (base_obj != nullptr && over_obj != nullptr) {
        DeepMergeJsonObject(*base_obj, *over_obj);
        continue;
      }
    }
    base[key] = val;
  }
}

pike::json::Object& EnsureSubObject(pike::json::Object& root,
                                    std::string_view key) {
  auto it = root.find(key);
  if (it == root.end() || !it->second.IsObject()) {
    it = root.insert_or_assign(std::string{key},
                               pike::json::Value{pike::json::Object{}})
             .first;
  }
  return *it->second.AsObject();
}

pike::json::Value SerializeProviderEndpointToJson(
    const ProviderEndpointConfig& cfg) {
  pike::json::Object obj;
  if (!cfg.protocol.empty()) {
    obj["protocol"] = cfg.protocol;
  }
  if (!cfg.base_url.empty()) {
    obj["base_url"] = cfg.base_url;
  }
  if (!cfg.api_key_env.empty()) {
    obj["api_key_env"] = cfg.api_key_env;
  }
  if (!cfg.extra_headers.empty()) {
    pike::json::Object headers;
    for (const auto& [k, v] : cfg.extra_headers) {
      headers[k] = v;
    }
    obj["extra_headers"] = pike::json::Value{std::move(headers)};
  }
  if (cfg.prompt_cache_scope.has_value() && !cfg.prompt_cache_scope->empty()) {
    obj["prompt_cache_scope"] = *cfg.prompt_cache_scope;
  }
  if (!cfg.models.empty()) {
    pike::json::Array models_arr;
    models_arr.reserve(cfg.models.size());
    for (const DeclaredModelConfig& m : cfg.models) {
      pike::json::Object mobj;
      mobj["id"] = m.id;
      mobj["name"] = m.name;
      mobj["context_window"] = m.context_window;
      mobj["max_output_tokens"] = m.max_output_tokens;
      pike::json::Array modalities;
      modalities.reserve(m.input_modalities.size());
      for (const std::string& mod : m.input_modalities) {
        modalities.emplace_back(mod);
      }
      mobj["input_modalities"] = pike::json::Value{std::move(modalities)};
      if (const auto& reasoning_opt = m.reasoning_levels;
          reasoning_opt.has_value()) {
        pike::json::Array levels;
        levels.reserve(reasoning_opt->size());
        for (const std::string& lvl : *reasoning_opt) {
          levels.emplace_back(lvl);
        }
        mobj["reasoning_levels"] = pike::json::Value{std::move(levels)};
      }
      if (const auto& pricing_opt = m.pricing; pricing_opt.has_value()) {
        const DeclaredModelPricingConfig& pricing = *pricing_opt;
        pike::json::Object pobj;
        pobj["input_per_million"] = pricing.input_per_million;
        pobj["output_per_million"] = pricing.output_per_million;
        pobj["cache_read_per_million"] = pricing.cache_read_per_million;
        pobj["cache_write_per_million"] = pricing.cache_write_per_million;
        if (const auto& cw1h = pricing.cache_write_1h_per_million;
            cw1h.has_value()) {
          pobj["cache_write_1h_per_million"] = *cw1h;
        }
        mobj["pricing"] = pike::json::Value{std::move(pobj)};
      }
      models_arr.emplace_back(std::move(mobj));
    }
    obj["models"] = pike::json::Value{std::move(models_arr)};
  }
  return pike::json::Value{std::move(obj)};
}

void ApplyTuiPatchToJsonObject(pike::json::Object& root,
                               const UserSettingsPatch& patch) {
  auto tui = [&]() -> pike::json::Object& {
    return EnsureSubObject(root, "tui");
  };
  auto set_tui = [&](std::string_view key, const auto& opt) {
    if (opt.has_value()) {
      tui()[std::string{key}] = pike::json::Value{*opt};
    }
  };
  auto set_tui_sub = [&](std::string_view sub, std::string_view key,
                         const auto& opt) {
    if (opt.has_value()) {
      EnsureSubObject(tui(), sub)[std::string{key}] = pike::json::Value{*opt};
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
      tui()["fullscreen_wheel_scroll_lines"] = v;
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

void ApplyPatchToJsonObject(pike::json::Object& root,
                            const UserSettingsPatch& patch) {
  auto set_opt = [](pike::json::Object& obj, std::string_view key,
                    const auto& opt) {
    if (opt.has_value()) {
      obj[std::string{key}] = pike::json::Value{*opt};
    }
  };
  auto set_sub_opt = [](pike::json::Object& obj, std::string_view sub,
                        std::string_view key, const auto& opt) {
    if (opt.has_value()) {
      EnsureSubObject(obj, sub)[std::string{key}] = pike::json::Value{*opt};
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
      root["http_idle_timeout_ms"] = *patch.http_idle_timeout_ms;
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
    pike::json::Array arr;
    arr.reserve(patch.enabled_models->size());
    for (const std::string& m : *patch.enabled_models) {
      arr.emplace_back(m);
    }
    root["enabled_models"] = pike::json::Value{std::move(arr)};
  }
  if (!patch.providers.empty()) {
    const auto it = root.find("providers");
    const bool had = (it != root.end() && it->second.IsObject());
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
          providers[name] = SerializeProviderEndpointToJson(*maybe_cfg);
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

  pike::json::Value merged_obj{pike::json::Object{}};

  if (auto user_json =
          ReadConfigJsonObject(out.user_path, "user", out.diagnostics)) {
    const auto& user_map = *user_json->AsObject();
    ValidateConfigTreeKeys(user_map, out.user_path, "user", out.diagnostics);
    out.user = DecodeSettings(user_map, out.user_path, "user", out.diagnostics);
    merged_obj = std::move(*user_json);
  }

  if (project_trusted) {
    if (auto proj_json = ReadConfigJsonObject(out.project_path, "project",
                                              out.diagnostics)) {
      out.project_loaded = true;
      auto& proj_map = *proj_json->AsObject();
      ValidateConfigTreeKeys(proj_map, out.project_path, "project",
                             out.diagnostics);
      out.project = DecodeSettings(proj_map, out.project_path, "project",
                                   out.diagnostics);

      for (std::string_view global_key : kGlobalOnlyKeys) {
        proj_map.erase(std::string{global_key});
      }
      DeepMergeJsonObject(*merged_obj.AsObject(), proj_map);
    }
  }

  if (!out.project_loaded) {
    out.merged = out.user;
    return out;
  }

  std::vector<ResourceDiagnostic> merged_ignored_diags;
  out.merged = DecodeSettings(*merged_obj.AsObject(), "", "merged",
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

  pike::json::Value root{pike::json::Object{}};
  if (fs::exists(target, ec) && !ec) {
    std::string read_err;
    const auto content =
        detail::ReadTextFile(config_path, read_err, /*strip_bom=*/true);
    if (!content.has_value()) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to read config.json: " + read_err);
    }
    if (!detail::TrimAscii(*content).empty()) {
      auto parsed = pike::json::Parse(*content);
      if (!parsed.has_value()) {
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

  const fs::path parent = target.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create config directory: " + ec.message());
    }
  }

  std::string serialized = pike::json::WritePretty(root);
  if (serialized.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize config.json");
  }
  serialized.push_back('\n');

  return pike::WriteFileAtomically(
      config_path, serialized,
      {.mode = 0644, .fsync = false, .label = "config.json"});
}

}  // namespace pike::config
