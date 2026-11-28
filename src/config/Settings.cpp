#include "pike/config/Settings.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/UniqueFd.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::config {

// ---- Declarative snake_case config.json Wire Structs (ADR-0001) ------------
// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
namespace config_wire {

using BoolOrString = std::variant<bool, std::string>;
using NumberOrString = std::variant<double, std::string>;

struct ProviderEndpointWire {
  std::optional<std::string> protocol{};
  std::optional<std::string> base_url{};
  std::optional<std::string> api_key_env{};
  std::optional<std::map<std::string, std::string>> extra_headers{};
  std::optional<std::vector<DeclaredModelConfig>> models{};
};

struct SandboxPolicyWire {
  std::optional<bool> enabled{};
  std::optional<bool> allow_network{};
  std::optional<std::vector<std::string>> writable_paths{};
  std::optional<double> max_memory_mb{};
  std::optional<double> max_pids{};
};

struct CompactionWire {
  std::optional<bool> enabled{};
  std::optional<double> reserve_tokens{};
  std::optional<double> keep_recent_tokens{};
};

struct BranchSummaryWire {
  std::optional<double> reserve_tokens{};
  std::optional<bool> skip_prompt{};
};

struct RetryWire {
  std::optional<bool> enabled{};
  std::optional<double> max_retries{};
  std::optional<double> base_delay_ms{};
  std::optional<double> max_agent_delay_ms{};
};

struct TerminalWire {
  std::optional<bool> show_images{};
  std::optional<double> image_width_cells{};
  std::optional<bool> clear_on_shrink{};
  std::optional<bool> show_terminal_progress{};
  std::optional<BoolOrString> hyperlinks{};
  std::optional<BoolOrString> images{};
  std::optional<BoolOrString> true_color{};
};

struct ImageWire {
  std::optional<bool> auto_resize{};
  std::optional<bool> block_images{};
};

struct MarkdownWire {
  std::optional<std::string> code_block_indent{};
  std::optional<std::string> mermaid{};
};

struct TuiWire {
  std::optional<std::string> default_provider{};
  std::optional<std::map<std::string, std::string>> model_thinking_levels{};
  std::optional<std::string> theme{};
  std::optional<std::string> mode{};
  std::optional<BoolOrString> quiet_startup{};
  std::optional<bool> hide_thinking_block{};
  std::optional<bool> show_cache_miss_notices{};
  std::optional<bool> enable_skill_commands{};
  std::optional<std::string> external_editor{};
  std::optional<std::string> double_escape_action{};
  std::optional<std::string> tree_filter_mode{};
  std::optional<double> editor_padding_x{};
  std::optional<double> output_pad{};
  std::optional<double> autocomplete_max_visible{};
  std::optional<bool> show_hardware_cursor{};
  std::optional<std::string> fullscreen_exit_output{};
  std::optional<std::string> fullscreen_scrollbar{};
  std::optional<bool> fullscreen_copy_on_select{};
  std::optional<NumberOrString> fullscreen_wheel_scroll_lines{};
  std::optional<BranchSummaryWire> branch_summary{};
  std::optional<TerminalWire> terminal{};
  std::optional<ImageWire> images{};
  std::optional<MarkdownWire> markdown{};
};

struct ConfigWire {
  std::optional<std::string> default_model{};
  std::optional<std::string> default_thinking{};
  std::optional<std::vector<std::string>> default_tools{};
  std::optional<std::vector<std::string>> enabled_models{};
  std::optional<std::map<std::string, ProviderEndpointWire>> providers{};
  std::optional<CompactionWire> compaction{};
  std::optional<RetryWire> retry{};
  std::optional<SandboxPolicyWire> sandbox{};
  std::optional<TuiWire> tui{};
  std::optional<std::vector<std::string>> skill_dirs{};
  std::optional<std::vector<std::string>> prompt_dirs{};
  std::optional<std::vector<std::string>> theme_dirs{};
  std::optional<std::string> default_project_trust{};
  std::optional<std::string> steering_mode{};
  std::optional<std::string> follow_up_mode{};
  std::optional<std::string> http_proxy{};
  std::optional<NumberOrString> http_idle_timeout_ms{};
};

}  // namespace config_wire

namespace {

namespace fs = std::filesystem;

constexpr glz::opts kWireReadOpts{.error_on_unknown_keys = false};

constexpr auto kGlobalOnlyKeys = std::to_array<std::string_view>({
    "default_project_trust",
});

void EmitWarning(std::vector<ResourceDiagnostic>& diagnostics,
                 const std::string& path, std::string message) {
  diagnostics.push_back(ResourceDiagnostic{
      .severity = DiagnosticSeverity::kWarning,
      .scope = "config",
      .path = path,
      .message = std::move(message),
  });
}

void EmitError(std::vector<ResourceDiagnostic>& diagnostics,
               const std::string& path, std::string message) {
  diagnostics.push_back(ResourceDiagnostic{
      .severity = DiagnosticSeverity::kError,
      .scope = "config",
      .path = path,
      .message = std::move(message),
  });
}

template <typename T>
struct UnwrapOptional {
  using Type = T;
};
template <typename T>
struct UnwrapOptional<std::optional<T>> {
  using Type = T;
};

template <typename T>
struct StringMapValue {
  static constexpr bool kIsMap = false;
  using Type = void;
};
template <typename V>
struct StringMapValue<std::map<std::string, V>> {
  static constexpr bool kIsMap = true;
  using Type = V;
};

template <typename T>
struct VectorValue {
  static constexpr bool kIsVector = false;
  using Type = void;
};
template <typename E>
struct VectorValue<std::vector<E>> {
  static constexpr bool kIsVector = true;
  using Type = E;
};

template <typename T>
inline constexpr bool kIsNestedWireStruct =
    std::is_aggregate_v<T> && std::is_class_v<T> &&
    !std::is_same_v<T, std::string>;

static_assert(kIsNestedWireStruct<DeclaredModelPricingConfig>);
static_assert(kIsNestedWireStruct<DeclaredModelConfig>);

template <typename WireT>
void ValidateConfigTreeKeys(const glz::generic::object_t& obj,
                            const std::string& path,
                            std::string_view scope_label,
                            std::vector<ResourceDiagnostic>& diagnostics,
                            std::string_view prefix = {}) {
  constexpr auto kWireKeys = glz::reflect<WireT>::keys;
  constexpr std::size_t kFieldCount = glz::reflect<WireT>::size;

  for (const auto& [key, val] : obj) {
    (void)val;
    if (prefix.empty() && key == "$schema") {
      continue;
    }
    if (std::find(kWireKeys.begin(), kWireKeys.end(), key) == kWireKeys.end()) {
      const std::string full_key =
          prefix.empty() ? key : (std::string{prefix} + "." + key);
      EmitWarning(diagnostics, path,
                  "unknown " + std::string{scope_label} + " config.json key '" +
                      full_key + "' (ignored)");
    }
  }

  WireT dummy{};
  auto tie = glz::to_tie(dummy);
  [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    (([&] {
       using RawField = std::remove_cvref_t<decltype(glz::get<Is>(tie))>;
       using Inner = typename UnwrapOptional<RawField>::Type;
       if constexpr (kIsNestedWireStruct<Inner> ||
                     (StringMapValue<Inner>::kIsMap &&
                      kIsNestedWireStruct<
                          typename StringMapValue<Inner>::Type>)) {
         constexpr std::string_view kKey = kWireKeys[Is];
         const auto it = obj.find(kKey);
         if (it == obj.end() || !it->second.is_object()) {
           return;
         }
         const std::string full_key =
             prefix.empty() ? std::string{kKey}
                            : (std::string{prefix} + "." + std::string{kKey});
         if constexpr (kIsNestedWireStruct<Inner>) {
           ValidateConfigTreeKeys<Inner>(it->second.get_object(), path,
                                         scope_label, diagnostics, full_key);
         } else {
           using MapElem = typename StringMapValue<Inner>::Type;
           for (const auto& [map_key, map_val] : it->second.get_object()) {
             if (map_val.is_object()) {
               ValidateConfigTreeKeys<MapElem>(map_val.get_object(), path,
                                               scope_label, diagnostics,
                                               full_key + "." + map_key);
             }
           }
         }
       } else if constexpr (VectorValue<Inner>::kIsVector &&
                            kIsNestedWireStruct<
                                typename VectorValue<Inner>::Type>) {
         constexpr std::string_view kKey = kWireKeys[Is];
         const auto it = obj.find(kKey);
         if (it == obj.end() || !it->second.is_array()) {
           return;
         }
         const std::string full_key =
             prefix.empty() ? std::string{kKey}
                            : (std::string{prefix} + "." + std::string{kKey});
         using VecElem = typename VectorValue<Inner>::Type;
         const auto& arr = it->second.get_array();
         for (std::size_t idx = 0; idx < arr.size(); ++idx) {
           if (arr[idx].is_object()) {
             ValidateConfigTreeKeys<VecElem>(
                 arr[idx].get_object(), path, scope_label, diagnostics,
                 full_key + "[" + std::to_string(idx) + "]");
           }
         }
       }
     }()),
     ...);
  }(std::make_index_sequence<kFieldCount>{});
}

template <typename SubWire>
SubWire DecodeObjectIsolated(const glz::generic::object_t& obj,
                             std::string_view prefix, const std::string& path,
                             std::string_view scope_label,
                             std::vector<ResourceDiagnostic>& diagnostics) {
  glz::generic wrapper = obj;
  const auto dumped = wrapper.dump();
  SubWire wire{};
  if (!dumped.has_value()) {
    return wire;
  }
  if (!glz::read<kWireReadOpts>(wire, *dumped)) {
    return wire;
  }

  // O(K) per-field isolation: serialize and probe each key independently so a
  // single mistyped field emits an exact diagnostic without re-serializing all
  // previously accepted keys on every step.
  wire = SubWire{};
  for (const auto& [key, val] : obj) {
    glz::generic single = glz::generic::object_t{};
    single.get_object().emplace(key, val);
    const auto single_json = single.dump();
    if (!single_json.has_value()) {
      continue;
    }
    SubWire probe{};
    if (const auto ec = glz::read<kWireReadOpts>(probe, *single_json); ec) {
      const std::string full_key =
          prefix.empty() ? key : (std::string{prefix} + "." + key);
      if (val.is_object() && prefix.empty() && key == "tui") {
        // Recurse into `tui` so one bad nested field doesn't discard sibling
        // `tui.*` fields.
        continue;
      }
      EmitWarning(diagnostics, path,
                  "invalid " + std::string{scope_label} + " config.json key '" +
                      full_key + "': " + glz::format_error(ec, *single_json));
    } else {
      (void)glz::read<kWireReadOpts>(wire, *single_json);
    }
  }
  return wire;
}

config_wire::ConfigWire DecodeConfigWire(
    const glz::generic::object_t& obj, const std::string& path,
    std::string_view scope_label,
    std::vector<ResourceDiagnostic>& diagnostics) {
  config_wire::ConfigWire wire = DecodeObjectIsolated<config_wire::ConfigWire>(
      obj, "", path, scope_label, diagnostics);
  if (!wire.tui.has_value()) {
    if (const auto it = obj.find("tui");
        it != obj.end() && it->second.is_object()) {
      wire.tui = DecodeObjectIsolated<config_wire::TuiWire>(
          it->second.get_object(), "tui", path, scope_label, diagnostics);
    }
  }
  return wire;
}

template <typename IntT>
void AssignNonNeg(const std::optional<double>& src, IntT& dst) {
  if (!src.has_value() || !std::isfinite(*src) || *src < 0.0) {
    return;
  }
  constexpr double kMax = static_cast<double>(std::numeric_limits<IntT>::max());
  if (*src >= kMax) {
    dst = std::numeric_limits<IntT>::max();
  } else {
    dst = static_cast<IntT>(*src);
  }
}

std::optional<std::string> NormalizeBoolOrString(
    const std::optional<config_wire::BoolOrString>& src) {
  if (!src.has_value()) {
    return std::nullopt;
  }
  if (const bool* b = std::get_if<bool>(&*src)) {
    return *b ? std::string{"true"} : std::string{"false"};
  }
  return std::get<std::string>(*src);
}

void ProjectProvidersWire(const config_wire::ConfigWire& w, Settings& s) {
  if (!w.providers.has_value()) {
    return;
  }
  for (const auto& [name, pw] : *w.providers) {
    ProviderEndpointConfig cfg{};
    if (pw.protocol.has_value() && !pw.protocol->empty()) {
      cfg.protocol = *pw.protocol;
    }
    if (pw.base_url.has_value()) {
      cfg.base_url = *pw.base_url;
    }
    if (pw.api_key_env.has_value()) {
      cfg.api_key_env = *pw.api_key_env;
    }
    if (pw.extra_headers.has_value()) {
      cfg.extra_headers = *pw.extra_headers;
    }
    if (pw.models.has_value()) {
      cfg.models.reserve(pw.models->size());
      for (DeclaredModelConfig model : *pw.models) {
        if (model.context_window < 0) {
          model.context_window = 0;
        }
        if (model.max_output_tokens < 0) {
          model.max_output_tokens = 0;
        }
        if (model.pricing.has_value()) {
          auto& p = *model.pricing;
          if (!std::isfinite(p.input_per_million) ||
              p.input_per_million < 0.0) {
            p.input_per_million = 0.0;
          }
          if (!std::isfinite(p.output_per_million) ||
              p.output_per_million < 0.0) {
            p.output_per_million = 0.0;
          }
          if (!std::isfinite(p.cache_read_per_million) ||
              p.cache_read_per_million < 0.0) {
            p.cache_read_per_million = 0.0;
          }
          if (!std::isfinite(p.cache_write_per_million) ||
              p.cache_write_per_million < 0.0) {
            p.cache_write_per_million = 0.0;
          }
          if (p.cache_write_1h_per_million.has_value() &&
              (!std::isfinite(*p.cache_write_1h_per_million) ||
               *p.cache_write_1h_per_million < 0.0)) {
            p.cache_write_1h_per_million = std::nullopt;
          }
        }
        cfg.models.push_back(std::move(model));
      }
    }
    s.providers[name] = std::move(cfg);
  }
}

void ProjectCompactionWire(const config_wire::ConfigWire& w, Settings& s) {
  if (!w.compaction.has_value()) {
    return;
  }
  const auto& c = *w.compaction;
  if (c.enabled.has_value()) {
    s.compaction.enabled = *c.enabled;
  }
  AssignNonNeg(c.reserve_tokens, s.compaction.reserve_tokens);
  AssignNonNeg(c.keep_recent_tokens, s.compaction.keep_recent_tokens);
}

void ProjectRetryWire(const config_wire::ConfigWire& w, Settings& s) {
  if (!w.retry.has_value()) {
    return;
  }
  const auto& r = *w.retry;
  if (r.enabled.has_value()) {
    s.retry.enabled = *r.enabled;
  }
  AssignNonNeg(r.max_retries, s.retry.max_retries);
  AssignNonNeg(r.base_delay_ms, s.retry.base_delay_ms);
  AssignNonNeg(r.max_agent_delay_ms, s.retry.max_agent_delay_ms);
}

void ProjectSandboxWire(const config_wire::ConfigWire& w, Settings& s) {
  if (!w.sandbox.has_value()) {
    return;
  }
  const auto& sb = *w.sandbox;
  if (sb.enabled.has_value()) {
    s.sandbox.enabled = *sb.enabled;
  }
  if (sb.allow_network.has_value()) {
    s.sandbox.allow_network = *sb.allow_network;
  }
  if (sb.writable_paths.has_value()) {
    s.sandbox.writable_paths = *sb.writable_paths;
  }
  AssignNonNeg(sb.max_memory_mb, s.sandbox.max_memory_mb);
  AssignNonNeg(sb.max_pids, s.sandbox.max_pids);
}

void ProjectTuiTerminalWire(const config_wire::TerminalWire& term,
                            TerminalSettings& out) {
  if (term.show_images.has_value()) {
    out.show_images = *term.show_images;
  }
  AssignNonNeg(term.image_width_cells, out.image_width_cells);
  if (term.clear_on_shrink.has_value()) {
    out.clear_on_shrink = *term.clear_on_shrink;
  }
  if (term.show_terminal_progress.has_value()) {
    out.show_terminal_progress = *term.show_terminal_progress;
  }
  if (auto hl = NormalizeBoolOrString(term.hyperlinks);
      hl == "auto" || hl == "true" || hl == "false") {
    out.hyperlinks = std::move(hl);
  }
  if (auto im = NormalizeBoolOrString(term.images);
      im == "kitty" || im == "iterm2" || im == "auto" || im == "false") {
    out.images = std::move(im);
  }
  if (auto tc = NormalizeBoolOrString(term.true_color);
      tc == "auto" || tc == "true" || tc == "false") {
    out.true_color = std::move(tc);
  }
}

void ProjectTuiNestedWire(const config_wire::TuiWire& t, TuiSettings& tui) {
  if (t.branch_summary.has_value()) {
    AssignNonNeg(t.branch_summary->reserve_tokens,
                 tui.branch_summary.reserve_tokens);
    if (t.branch_summary->skip_prompt.has_value()) {
      tui.branch_summary.skip_prompt = *t.branch_summary->skip_prompt;
    }
  }
  if (t.terminal.has_value()) {
    ProjectTuiTerminalWire(*t.terminal, tui.terminal);
  }
  if (t.images.has_value()) {
    if (t.images->auto_resize.has_value()) {
      tui.images.auto_resize = *t.images->auto_resize;
    }
    if (t.images->block_images.has_value()) {
      tui.images.block_images = *t.images->block_images;
    }
  }
  if (t.markdown.has_value()) {
    if (t.markdown->code_block_indent.has_value()) {
      tui.markdown.code_block_indent = *t.markdown->code_block_indent;
    }
    if (t.markdown->mermaid == "off" || t.markdown->mermaid == "final" ||
        t.markdown->mermaid == "streaming") {
      tui.markdown.mermaid = *t.markdown->mermaid;
    }
  }
}

void ProjectTuiWire(const config_wire::TuiWire& t, TuiSettings& tui) {
  if (t.default_provider.has_value()) {
    tui.default_provider = t.default_provider;
  }
  if (t.model_thinking_levels.has_value()) {
    tui.model_thinking_levels = *t.model_thinking_levels;
  }
  if (t.theme.has_value()) {
    tui.theme = t.theme;
  }
  if (t.mode == "fullscreen" || t.mode == "regular") {
    tui.mode = *t.mode;
  }
  if (const auto q = NormalizeBoolOrString(t.quiet_startup);
      q == "false" || q == "true" || q == "header") {
    tui.quiet_startup = *q;
  }
  if (t.hide_thinking_block.has_value()) {
    tui.hide_thinking_block = *t.hide_thinking_block;
  }
  if (t.show_cache_miss_notices.has_value()) {
    tui.show_cache_miss_notices = *t.show_cache_miss_notices;
  }
  if (t.enable_skill_commands.has_value()) {
    tui.enable_skill_commands = *t.enable_skill_commands;
  }
  if (t.external_editor.has_value()) {
    tui.external_editor = t.external_editor;
  }
  if (t.double_escape_action == "tree" || t.double_escape_action == "fork" ||
      t.double_escape_action == "none") {
    tui.double_escape_action = *t.double_escape_action;
  }
  if (t.tree_filter_mode == "default" || t.tree_filter_mode == "no_tools" ||
      t.tree_filter_mode == "user_only" ||
      t.tree_filter_mode == "labeled_only" || t.tree_filter_mode == "all") {
    tui.tree_filter_mode = *t.tree_filter_mode;
  }
  AssignNonNeg(t.editor_padding_x, tui.editor_padding_x);
  AssignNonNeg(t.output_pad, tui.output_pad);
  AssignNonNeg(t.autocomplete_max_visible, tui.autocomplete_max_visible);
  if (t.show_hardware_cursor.has_value()) {
    tui.show_hardware_cursor = t.show_hardware_cursor;
  }
  if (t.fullscreen_exit_output == "transcript" ||
      t.fullscreen_exit_output == "resume_hint") {
    tui.fullscreen_exit_output = *t.fullscreen_exit_output;
  }
  if (t.fullscreen_scrollbar == "auto" || t.fullscreen_scrollbar == "always" ||
      t.fullscreen_scrollbar == "hidden") {
    tui.fullscreen_scrollbar = *t.fullscreen_scrollbar;
  }
  if (t.fullscreen_copy_on_select.has_value()) {
    tui.fullscreen_copy_on_select = *t.fullscreen_copy_on_select;
  }
  if (t.fullscreen_wheel_scroll_lines.has_value()) {
    if (const auto* str =
            std::get_if<std::string>(&*t.fullscreen_wheel_scroll_lines)) {
      if (*str == "auto") {
        tui.fullscreen_wheel_scroll_lines = "auto";
      }
    } else if (const auto* num =
                   std::get_if<double>(&*t.fullscreen_wheel_scroll_lines);
               num != nullptr && std::isfinite(*num)) {
      const int clamped = std::clamp(static_cast<int>(*num), 1, 100);
      tui.fullscreen_wheel_scroll_lines = std::to_string(clamped);
    }
  }
  ProjectTuiNestedWire(t, tui);
}

Settings ProjectSettingsFromWire(const config_wire::ConfigWire& w) {
  Settings s;
  if (w.default_model.has_value()) {
    s.default_model = w.default_model;
  }
  if (w.default_thinking.has_value()) {
    s.default_thinking = w.default_thinking;
  }
  if (w.default_tools.has_value()) {
    s.default_tools = w.default_tools;
  }
  if (w.enabled_models.has_value()) {
    s.enabled_models = *w.enabled_models;
  }
  ProjectProvidersWire(w, s);
  ProjectCompactionWire(w, s);
  ProjectRetryWire(w, s);
  ProjectSandboxWire(w, s);
  if (w.tui.has_value()) {
    ProjectTuiWire(*w.tui, s.tui);
  }
  if (w.skill_dirs.has_value()) {
    s.skill_dirs = *w.skill_dirs;
  }
  if (w.prompt_dirs.has_value()) {
    s.prompt_dirs = *w.prompt_dirs;
  }
  if (w.theme_dirs.has_value()) {
    s.theme_dirs = *w.theme_dirs;
  }
  if (w.default_project_trust.has_value()) {
    if (const auto parsed =
            ParseDefaultProjectTrust(*w.default_project_trust)) {
      s.default_project_trust = *parsed;
    }
  }
  if (w.steering_mode.has_value()) {
    if (const auto m = ParseQueueDeliveryMode(*w.steering_mode)) {
      s.steering_mode = *m;
    }
  }
  if (w.follow_up_mode.has_value()) {
    if (const auto m = ParseQueueDeliveryMode(*w.follow_up_mode)) {
      s.follow_up_mode = *m;
    }
  }
  if (w.http_proxy.has_value() && !w.http_proxy->empty()) {
    s.http_proxy = w.http_proxy;
  }
  if (w.http_idle_timeout_ms.has_value()) {
    if (const auto* str = std::get_if<std::string>(&*w.http_idle_timeout_ms)) {
      if (*str == "disabled") {
        s.http_idle_timeout_ms = 0;
      }
    } else if (const auto* num = std::get_if<double>(&*w.http_idle_timeout_ms);
               num != nullptr && std::isfinite(*num) && *num >= 0.0) {
      s.http_idle_timeout_ms = static_cast<std::uint64_t>(*num);
    }
  }
  return s;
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
    EmitError(diagnostics, path,
              "failed to read " + std::string{scope_label} +
                  " config.json: " + read_err);
    return std::nullopt;
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, *content); ec) {
    EmitError(diagnostics, path,
              "failed to parse " + std::string{scope_label} +
                  " config.json: " + glz::format_error(ec, *content));
    return std::nullopt;
  }
  if (!parsed.is_object()) {
    EmitError(diagnostics, path,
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
        auto it = base.find(key);
        if (it != base.end() && it->second.is_array()) {
          auto& base_arr = it->second.get_array();
          for (const glz::generic& item : arr) {
            base_arr.push_back(item);
          }
          continue;
        }
      }
      base[key] = val;
      continue;
    }

    auto it = base.find(key);
    if (it != base.end() && it->second.is_object() && val.is_object()) {
      DeepMergeJsonObject(it->second.get_object(), val.get_object());
    } else {
      base[key] = val;
    }
  }
}

glz::generic::object_t& EnsureSubObject(glz::generic::object_t& root,
                                        std::string_view key) {
  auto it = root.find(key);
  if (it == root.end() || !it->second.is_object()) {
    root[std::string{key}] = glz::generic::object_t{};
  }
  return root[std::string{key}].get_object();
}

pike::Result<glz::generic> SerializeProviderEndpointToJson(
    const ProviderEndpointConfig& cfg) {
  config_wire::ProviderEndpointWire wire{};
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
  if (!cfg.models.empty()) {
    wire.models = cfg.models;
  }
  std::string encoded;
  if (const auto ec =
          glz::write<glz::opts{.skip_null_members = true}>(wire, encoded);
      ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize provider endpoint config");
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, encoded);
      ec || !parsed.is_object()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to convert serialized provider endpoint config "
                      "to JSON object");
  }
  return parsed;
}

pike::Status ApplyCorePatchToJsonObject(glz::generic::object_t& root,
                                        const UserSettingsPatch& patch) {
  if (patch.clear_default_model) {
    root.erase("default_model");
  } else if (patch.default_model.has_value()) {
    root["default_model"] = *patch.default_model;
  }
  if (patch.default_thinking.has_value()) {
    root["default_thinking"] = *patch.default_thinking;
  }
  if (patch.http_idle_timeout_ms.has_value()) {
    if (*patch.http_idle_timeout_ms == 0) {
      root["http_idle_timeout_ms"] = "disabled";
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
  if (patch.auto_compaction_enabled.has_value()) {
    EnsureSubObject(root, "compaction")["enabled"] =
        *patch.auto_compaction_enabled;
  }
  if (patch.auto_retry_enabled.has_value()) {
    EnsureSubObject(root, "retry")["enabled"] = *patch.auto_retry_enabled;
  }
  if (patch.clear_enabled_models) {
    root.erase("enabled_models");
  } else if (patch.enabled_models.has_value()) {
    glz::generic::array_t arr;
    arr.reserve(patch.enabled_models->size());
    for (const std::string& m : *patch.enabled_models) {
      arr.emplace_back(m);
    }
    root["enabled_models"] = arr;
  }
  if (!patch.providers.empty()) {
    const auto it = root.find("providers");
    const bool had_providers = (it != root.end() && it->second.is_object());
    bool has_upsert = false;
    for (const auto& [name, maybe_cfg] : patch.providers) {
      if (!name.empty() && maybe_cfg.has_value()) {
        has_upsert = true;
        break;
      }
    }
    if (had_providers || has_upsert) {
      auto& providers = EnsureSubObject(root, "providers");
      for (const auto& [name, maybe_cfg] : patch.providers) {
        if (name.empty()) {
          continue;
        }
        if (maybe_cfg.has_value()) {
          PIKE_ASSIGN_OR_RETURN(glz::generic serialized_ep,
                                SerializeProviderEndpointToJson(*maybe_cfg));
          providers[name] = std::move(serialized_ep);
        } else {
          providers.erase(name);
        }
      }
      if (providers.empty()) {
        root.erase("providers");
      }
    }
  }
  return pike::Ok();
}

bool HasTuiPatchFields(const UserSettingsPatch& patch) {
  const bool top =
      patch.default_provider.has_value() || patch.theme.has_value() ||
      !patch.model_thinking_levels.empty() ||
      patch.show_cache_miss_notices.has_value() ||
      patch.quiet_startup.has_value() ||
      patch.double_escape_action.has_value() ||
      patch.tree_filter_mode.has_value() ||
      patch.enable_skill_commands.has_value() || patch.tui_mode.has_value();
  const bool layout = patch.fullscreen_exit_output.has_value() ||
                      patch.fullscreen_scrollbar.has_value() ||
                      patch.fullscreen_copy_on_select.has_value() ||
                      patch.fullscreen_wheel_scroll_lines.has_value() ||
                      patch.hide_thinking_block.has_value() ||
                      patch.editor_padding_x.has_value() ||
                      patch.output_pad.has_value() ||
                      patch.autocomplete_max_visible.has_value() ||
                      patch.show_hardware_cursor.has_value();
  const bool media =
      patch.show_images.has_value() || patch.image_width_cells.has_value() ||
      patch.auto_resize_images.has_value() || patch.block_images.has_value() ||
      patch.clear_on_shrink.has_value() ||
      patch.show_terminal_progress.has_value() ||
      patch.markdown_mermaid.has_value();
  return top || layout || media;
}

pike::Status ApplyPatchToJsonObject(glz::generic::object_t& root,
                                    const UserSettingsPatch& patch) {
  PIKE_TRY(ApplyCorePatchToJsonObject(root, patch));
  if (!HasTuiPatchFields(patch)) {
    return pike::Ok();
  }

  auto& tui = EnsureSubObject(root, "tui");
  if (patch.default_provider.has_value()) {
    tui["default_provider"] = *patch.default_provider;
  }
  if (patch.theme.has_value()) {
    tui["theme"] = *patch.theme;
  }
  if (!patch.model_thinking_levels.empty()) {
    auto& mtl = EnsureSubObject(tui, "model_thinking_levels");
    for (const auto& [model_key, maybe_level] : patch.model_thinking_levels) {
      if (maybe_level.has_value()) {
        mtl[model_key] = *maybe_level;
      } else {
        mtl.erase(model_key);
      }
    }
    if (mtl.empty()) {
      tui.erase("model_thinking_levels");
    }
  }
  if (patch.show_cache_miss_notices.has_value()) {
    tui["show_cache_miss_notices"] = *patch.show_cache_miss_notices;
  }
  if (patch.quiet_startup.has_value()) {
    if (*patch.quiet_startup == "true") {
      tui["quiet_startup"] = true;
    } else if (*patch.quiet_startup == "false") {
      tui["quiet_startup"] = false;
    } else {
      tui["quiet_startup"] = *patch.quiet_startup;
    }
  }
  if (patch.double_escape_action.has_value()) {
    tui["double_escape_action"] = *patch.double_escape_action;
  }
  if (patch.tree_filter_mode.has_value()) {
    tui["tree_filter_mode"] = *patch.tree_filter_mode;
  }
  if (patch.enable_skill_commands.has_value()) {
    tui["enable_skill_commands"] = *patch.enable_skill_commands;
  }
  if (patch.tui_mode.has_value()) {
    tui["mode"] = *patch.tui_mode;
  }
  if (patch.fullscreen_exit_output.has_value()) {
    tui["fullscreen_exit_output"] = *patch.fullscreen_exit_output;
  }
  if (patch.fullscreen_scrollbar.has_value()) {
    tui["fullscreen_scrollbar"] = *patch.fullscreen_scrollbar;
  }
  if (patch.fullscreen_copy_on_select.has_value()) {
    tui["fullscreen_copy_on_select"] = *patch.fullscreen_copy_on_select;
  }
  if (patch.fullscreen_wheel_scroll_lines.has_value()) {
    if (*patch.fullscreen_wheel_scroll_lines == "auto") {
      tui["fullscreen_wheel_scroll_lines"] = "auto";
    } else {
      char* end = nullptr;
      const long v =
          std::strtol(patch.fullscreen_wheel_scroll_lines->c_str(), &end, 10);
      if (end != patch.fullscreen_wheel_scroll_lines->c_str() && *end == '\0' &&
          v >= 1 && v <= 100) {
        tui["fullscreen_wheel_scroll_lines"] = static_cast<double>(v);
      } else {
        tui["fullscreen_wheel_scroll_lines"] =
            *patch.fullscreen_wheel_scroll_lines;
      }
    }
  }
  if (patch.hide_thinking_block.has_value()) {
    tui["hide_thinking_block"] = *patch.hide_thinking_block;
  }
  if (patch.editor_padding_x.has_value()) {
    tui["editor_padding_x"] = static_cast<double>(*patch.editor_padding_x);
  }
  if (patch.output_pad.has_value()) {
    tui["output_pad"] = static_cast<double>(*patch.output_pad);
  }
  if (patch.autocomplete_max_visible.has_value()) {
    tui["autocomplete_max_visible"] =
        static_cast<double>(*patch.autocomplete_max_visible);
  }
  if (patch.show_hardware_cursor.has_value()) {
    tui["show_hardware_cursor"] = *patch.show_hardware_cursor;
  }
  if (patch.show_images.has_value() || patch.image_width_cells.has_value() ||
      patch.clear_on_shrink.has_value() ||
      patch.show_terminal_progress.has_value()) {
    auto& term = EnsureSubObject(tui, "terminal");
    if (patch.show_images.has_value()) {
      term["show_images"] = *patch.show_images;
    }
    if (patch.image_width_cells.has_value()) {
      term["image_width_cells"] = static_cast<double>(*patch.image_width_cells);
    }
    if (patch.clear_on_shrink.has_value()) {
      term["clear_on_shrink"] = *patch.clear_on_shrink;
    }
    if (patch.show_terminal_progress.has_value()) {
      term["show_terminal_progress"] = *patch.show_terminal_progress;
    }
  }
  if (patch.auto_resize_images.has_value() || patch.block_images.has_value()) {
    auto& imgs = EnsureSubObject(tui, "images");
    if (patch.auto_resize_images.has_value()) {
      imgs["auto_resize"] = *patch.auto_resize_images;
    }
    if (patch.block_images.has_value()) {
      imgs["block_images"] = *patch.block_images;
    }
  }
  if (patch.markdown_mermaid.has_value()) {
    EnsureSubObject(tui, "markdown")["mermaid"] = *patch.markdown_mermaid;
  }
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
    ValidateConfigTreeKeys<config_wire::ConfigWire>(
        user_json->get_object(), out.user_path, "user", out.diagnostics);
    const auto user_wire = DecodeConfigWire(
        user_json->get_object(), out.user_path, "user", out.diagnostics);
    out.user = ProjectSettingsFromWire(user_wire);
    merged_obj = std::move(*user_json);
  }

  if (project_trusted) {
    if (auto proj_json = ReadConfigJsonObject(out.project_path, "project",
                                              out.diagnostics)) {
      out.project_loaded = true;
      ValidateConfigTreeKeys<config_wire::ConfigWire>(
          proj_json->get_object(), out.project_path, "project",
          out.diagnostics);
      std::vector<ResourceDiagnostic> proj_diags;
      const auto proj_wire = DecodeConfigWire(
          proj_json->get_object(), out.project_path, "project", proj_diags);
      out.diagnostics.insert(out.diagnostics.end(), proj_diags.begin(),
                             proj_diags.end());
      out.project = ProjectSettingsFromWire(proj_wire);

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
  const auto merged_wire = DecodeConfigWire(merged_obj.get_object(), "",
                                            "merged", merged_ignored_diags);
  out.merged = ProjectSettingsFromWire(merged_wire);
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
  if (const auto write_ec =
          glz::write<glz::opts{.prettify = true}>(root, serialized);
      write_ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize config.json");
  }
  serialized.push_back('\n');

  const std::string tmp_path =
      config_path + ".tmp." + std::to_string(::getpid());
  pike::UniqueFile f = pike::OpenFile(tmp_path.c_str(), "wb");
  if (f == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to open config.json for writing");
  }
  const std::size_t n =
      std::fwrite(serialized.data(), 1, serialized.size(), f.get());
  const int close_rc = pike::CloseFile(f);
  if (n != serialized.size() || close_rc != 0) {
    fs::remove(fs::path{tmp_path}, ec);
    return pike::Fail(pike::ErrorCode::kIoError, "failed to write config.json");
  }
  fs::rename(fs::path{tmp_path}, target, ec);
  if (ec) {
    std::error_code rm_ec;
    fs::remove(fs::path{tmp_path}, rm_ec);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to commit config.json: " + ec.message());
  }
  return pike::Ok();
}

}  // namespace pike::config
