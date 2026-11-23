#include "pike/config/Settings.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::config {

// ---- Declarative settings Wire Structs (ADR-0013) ---------------------------
// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
// Field names mirror `spec/pi/schemas/settings.schema.json` (pi v1.6.0) and are
// mechanically checked against `spec/pi/parity/settings.parity.json` by
// `scripts/check_pi_parity.py`.
namespace settings_wire {

struct CompactionModelOverrideWire {
  std::optional<double> reserveTokens{};
  std::optional<double> keepRecentTokens{};
};

struct CompactionWire {
  std::optional<bool> enabled{};
  std::optional<double> reserveTokens{};
  std::optional<double> keepRecentTokens{};
  std::optional<std::map<std::string, CompactionModelOverrideWire>>
      modelOverrides{};
};

struct BranchSummaryWire {
  std::optional<double> reserveTokens{};
  std::optional<bool> skipPrompt{};
};

struct ProviderRetryWire {
  std::optional<double> timeoutMs{};
  std::optional<double> maxRetries{};
  std::optional<double> maxRetryDelayMs{};
};

struct RetryWire {
  std::optional<bool> enabled{};
  std::optional<double> maxRetries{};
  std::optional<double> baseDelayMs{};
  std::optional<double> maxAgentDelayMs{};
  std::optional<ProviderRetryWire> provider{};
};

struct TerminalWire {
  std::optional<bool> showImages{};
  std::optional<double> imageWidthCells{};
  std::optional<bool> clearOnShrink{};
  std::optional<bool> showTerminalProgress{};
  std::optional<std::variant<bool, std::string>> hyperlinks{};
  std::optional<std::variant<bool, std::string>> images{};
  std::optional<std::variant<bool, std::string>> trueColor{};
};

struct ImageWire {
  std::optional<bool> autoResize{};
  std::optional<bool> blockImages{};
};

struct ThinkingBudgetsWire {
  std::optional<double> minimal{};
  std::optional<double> low{};
  std::optional<double> medium{};
  std::optional<double> high{};
};

struct MarkdownWire {
  std::optional<std::string> codeBlockIndent{};
  std::optional<std::string> mermaid{};
};

struct CodemodeWire {
  std::optional<std::string> mode{};
  std::optional<double> inlineBudget{};
};

struct SettingsWire {
  std::optional<std::string> defaultProvider{};
  std::optional<std::string> defaultModel{};
  std::optional<std::string> defaultThinkingLevel{};
  std::optional<std::map<std::string, std::string>> modelThinkingLevels{};
  std::optional<std::string> transport{};
  std::optional<std::string> steeringMode{};
  std::optional<std::string> followUpMode{};
  std::optional<std::string> theme{};
  std::optional<CompactionWire> compaction{};
  std::optional<BranchSummaryWire> branchSummary{};
  std::optional<RetryWire> retry{};
  std::optional<bool> hideThinkingBlock{};
  std::optional<bool> showCacheMissNotices{};
  std::optional<std::string> externalEditor{};
  std::optional<std::string> shellPath{};
  std::optional<std::string> shellCommandPrefix{};
  std::optional<std::variant<bool, std::string>> quietStartup{};
  std::optional<std::string> defaultProjectTrust{};
  std::optional<std::vector<std::string>> skills{};
  std::optional<std::vector<std::string>> prompts{};
  std::optional<std::vector<std::string>> themes{};
  std::optional<bool> enableSkillCommands{};
  std::optional<TerminalWire> terminal{};
  std::optional<ImageWire> images{};
  std::optional<std::vector<std::string>> enabledModels{};
  std::optional<std::vector<std::string>> defaultTools{};
  std::optional<std::string> doubleEscapeAction{};
  std::optional<std::string> treeFilterMode{};
  std::optional<ThinkingBudgetsWire> thinkingBudgets{};
  std::optional<double> editorPaddingX{};
  std::optional<double> outputPad{};
  std::optional<double> autocompleteMaxVisible{};
  std::optional<bool> showHardwareCursor{};
  std::optional<MarkdownWire> markdown{};
  std::optional<CodemodeWire> codemode{};
  std::optional<std::string> sessionDir{};
  std::optional<std::string> httpProxy{};
  std::optional<std::variant<double, std::string>> httpIdleTimeoutMs{};
  std::optional<std::string> cacheWarming{};
  std::optional<std::string> tuiMode{};
  std::optional<std::string> fullscreenExitOutput{};
  std::optional<std::string> fullscreenScrollbar{};
  std::optional<bool> fullscreenCopyOnSelect{};
  std::optional<std::variant<double, std::string>> fullscreenWheelScrollLines{};
};

}  // namespace settings_wire

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kDefaultTools[] = {"read", "bash", "edit", "write"};
constexpr glz::opts kWireReadOpts{.error_on_unknown_keys = false};

// Valid upstream pi v1.6.0 keys intentionally excluded from Pike (ADR-0008,
// ADR-0011, ADR-0013). Mechanically verified against
// `spec/pi/parity/settings.parity.json` by `scripts/check_pi_parity.py`.
constexpr std::array<std::string_view, 16> kExcludedPiSettingsKeys = {
    "collapseChangelog",
    "deviceId",
    "enableAnalytics",
    "enableInstallTelemetry",
    "extensionChangelogVersions",
    "extensions",
    "lastChangelogVersion",
    "npmCommand",
    "packages",
    "queueMode",
    "selfUpdateCommand",
    "sessionShareDestination",
    "trackingId",
    "warnings",
    "websocketConnectTimeoutMs",
    "websockets",
};

constexpr std::array<std::string_view, 1> kExcludedPiRetryKeys = {
    "maxDelayMs",
};

[[nodiscard]] bool IsSupportedSettingsKey(std::string_view key) noexcept {
  if (key == "$schema") {
    return true;
  }
  constexpr auto kWireKeys = glz::reflect<settings_wire::SettingsWire>::keys;
  return std::find(kWireKeys.begin(), kWireKeys.end(), key) != kWireKeys.end();
}

template <typename Wire, std::size_t ExcludedN>
void TriageWireObjectKeys(
    const glz::generic& obj, std::string_view prefix,
    const std::array<std::string_view, ExcludedN>& excluded,
    std::string_view extra_supported, const std::string& path,
    std::string_view scope_label,
    std::vector<ResourceDiagnostic>& diagnostics) {
  if (!obj.is_object()) {
    return;
  }
  constexpr auto kWireKeys = glz::reflect<Wire>::keys;
  std::vector<std::string> unknown_keys;
  for (const auto& [key, unused_value] : obj.get_object()) {
    (void)unused_value;
    if (!extra_supported.empty() && key == extra_supported) {
      continue;
    }
    if (std::find(kWireKeys.begin(), kWireKeys.end(), key) != kWireKeys.end()) {
      continue;
    }
    if (std::find(excluded.begin(), excluded.end(), key) != excluded.end()) {
      continue;
    }
    unknown_keys.push_back(key);
  }
  std::sort(unknown_keys.begin(), unknown_keys.end());
  for (const std::string& key : unknown_keys) {
    const std::string full_key =
        prefix.empty() ? key : (std::string{prefix} + "." + key);
    diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "settings",
        .path = path,
        .message = "unknown " + std::string{scope_label} +
                   " settings.json key '" + full_key +
                   "' (not in pi v1.6.0 settings schema; check spelling)",
    });
  }
}

template <typename Wire, std::size_t ExcludedN = 0>
void TriageChildObject(
    const glz::generic& parent, std::string_view child_key,
    std::string_view prefix, const std::string& path,
    std::string_view scope_label, std::vector<ResourceDiagnostic>& diagnostics,
    const std::array<std::string_view, ExcludedN>& excluded = {}) {
  if (!parent.is_object()) {
    return;
  }
  const auto& map = parent.get_object();
  const auto it = map.find(std::string{child_key});
  if (it == map.end() || !it->second.is_object()) {
    return;
  }
  TriageWireObjectKeys<Wire>(it->second, prefix, excluded, {}, path,
                             scope_label, diagnostics);
}

std::optional<std::string> ReadFileIfExists(const std::string& path,
                                            std::string& error_out) {
  std::error_code ec;
  if (!fs::exists(fs::path{path}, ec)) {
    return std::nullopt;
  }
  return detail::ReadTextFile(path, error_out, /*strip_bom=*/true);
}

std::optional<std::uint64_t> AsNonNegUint(double d) noexcept {
  if (!std::isfinite(d) || d < 0.0) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(d);
}

std::optional<QueueDeliveryMode> ParseQueueMode(std::string_view value) {
  if (value == "all") {
    return QueueDeliveryMode::kAll;
  }
  if (value == "one-at-a-time") {
    return QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

bool IsGlobalOnlyKey(std::string_view key) noexcept {
  return key == "defaultProjectTrust" || key == "cacheWarming" ||
         key == "deviceId" || key == "selfUpdateCommand";
}

std::optional<std::vector<std::string>> AsRawStringArray(
    const glz::generic* node) {
  if (node == nullptr || !node->is_array()) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  for (const glz::generic& elem : node->get_array()) {
    if (elem.is_string()) {
      out.push_back(elem.get_string());
    }
  }
  return out;
}

glz::generic DeepMergeJsonObjects(const glz::generic& base,
                                  const glz::generic& overrides,
                                  bool strip_global_only) {
  glz::generic result = base.is_object() ? base : glz::generic::object_t{};
  if (!overrides.is_object()) {
    return result;
  }
  auto& out_map = result.get_object();
  for (const auto& [key, val] : overrides.get_object()) {
    if (strip_global_only && IsGlobalOnlyKey(key)) {
      continue;
    }
    if (key == "defaultTools") {
      const auto base_it = out_map.find(key);
      const auto base_tools = base_it != out_map.end()
                                  ? AsRawStringArray(&base_it->second)
                                  : std::nullopt;
      const auto over_tools = AsRawStringArray(&val);
      if (base_tools.has_value() && over_tools.has_value() &&
          !over_tools->empty() &&
          std::all_of(over_tools->begin(), over_tools->end(),
                      [](const std::string& e) { return IsToolModifier(e); })) {
        glz::generic::array_t combined;
        for (const std::string& s : *base_tools) {
          combined.emplace_back(s);
        }
        for (const std::string& s : *over_tools) {
          combined.emplace_back(s);
        }
        out_map[key] = combined;
      } else {
        out_map[key] = val;
      }
      continue;
    }
    const auto base_it = out_map.find(key);
    if (base_it != out_map.end() && base_it->second.is_object() &&
        val.is_object()) {
      out_map[key] = DeepMergeJsonObjects(base_it->second, val, false);
    } else {
      out_map[key] = val;
    }
  }
  return result;
}

void TriageSettingsKeys(const glz::generic& obj, const std::string& path,
                        std::string_view scope_label,
                        std::vector<ResourceDiagnostic>& diagnostics) {
  if (!obj.is_object()) {
    return;
  }
  TriageWireObjectKeys<settings_wire::SettingsWire>(
      obj, {}, kExcludedPiSettingsKeys, "$schema", path, scope_label,
      diagnostics);
  TriageChildObject<settings_wire::CompactionWire>(
      obj, "compaction", "compaction", path, scope_label, diagnostics);
  if (const auto comp_it = obj.get_object().find("compaction");
      comp_it != obj.get_object().end() && comp_it->second.is_object()) {
    const auto& comp_map = comp_it->second.get_object();
    if (const auto ov_it = comp_map.find("modelOverrides");
        ov_it != comp_map.end() && ov_it->second.is_object()) {
      for (const auto& [model_key, model_val] : ov_it->second.get_object()) {
        TriageWireObjectKeys<settings_wire::CompactionModelOverrideWire>(
            model_val, "compaction.modelOverrides." + model_key,
            std::array<std::string_view, 0>{}, {}, path, scope_label,
            diagnostics);
      }
    }
  }
  TriageChildObject<settings_wire::BranchSummaryWire>(
      obj, "branchSummary", "branchSummary", path, scope_label, diagnostics);
  TriageChildObject<settings_wire::RetryWire>(obj, "retry", "retry", path,
                                              scope_label, diagnostics,
                                              kExcludedPiRetryKeys);
  if (const auto retry_it = obj.get_object().find("retry");
      retry_it != obj.get_object().end() && retry_it->second.is_object()) {
    TriageChildObject<settings_wire::ProviderRetryWire>(
        retry_it->second, "provider", "retry.provider", path, scope_label,
        diagnostics);
  }
  TriageChildObject<settings_wire::TerminalWire>(
      obj, "terminal", "terminal", path, scope_label, diagnostics);
  TriageChildObject<settings_wire::ImageWire>(obj, "images", "images", path,
                                              scope_label, diagnostics);
  TriageChildObject<settings_wire::ThinkingBudgetsWire>(
      obj, "thinkingBudgets", "thinkingBudgets", path, scope_label,
      diagnostics);
  TriageChildObject<settings_wire::MarkdownWire>(
      obj, "markdown", "markdown", path, scope_label, diagnostics);
  TriageChildObject<settings_wire::CodemodeWire>(
      obj, "codemode", "codemode", path, scope_label, diagnostics);
}

settings_wire::SettingsWire DecodeSettingsWire(
    const glz::generic& obj, const std::string& path,
    std::string_view scope_label,
    std::vector<ResourceDiagnostic>* diagnostics) {
  settings_wire::SettingsWire wire{};
  if (!obj.is_object() || obj.get_object().empty()) {
    return wire;
  }
  auto dumped = obj.dump();
  if (!dumped.has_value()) {
    return wire;
  }
  if (!glz::read<kWireReadOpts>(wire, *dumped)) {
    return wire;
  }

  // Fallback: isolate per-key type mismatches so one invalid field emits a
  // diagnostic warning instead of discarding the rest of settings.json.
  wire = settings_wire::SettingsWire{};
  for (const auto& [key, val] : obj.get_object()) {
    if (!IsSupportedSettingsKey(key) || key == "$schema") {
      continue;
    }
    glz::generic single = glz::generic::object_t{};
    single.get_object()[key] = val;
    auto single_json = single.dump();
    if (!single_json.has_value()) {
      continue;
    }
    if (const auto ec = glz::read<kWireReadOpts>(wire, *single_json); ec) {
      if (diagnostics != nullptr) {
        diagnostics->push_back(ResourceDiagnostic{
            .severity = DiagnosticSeverity::kWarning,
            .scope = "settings",
            .path = path,
            .message = "invalid value for " + std::string{scope_label} +
                       " settings.json key '" + key +
                       "': " + glz::format_error(ec, *single_json),
        });
      }
    }
  }
  return wire;
}

template <typename Int>
void AssignNonNeg(const std::optional<double>& src, Int& dst) noexcept {
  if (!src.has_value()) {
    return;
  }
  if (auto v = AsNonNegUint(*src)) {
    dst = static_cast<Int>(*v);
  }
}

template <typename Int>
void AssignOptionalNonNeg(const std::optional<double>& src,
                          std::optional<Int>& dst) noexcept {
  if (!src.has_value()) {
    return;
  }
  if (auto v = AsNonNegUint(*src)) {
    dst = static_cast<Int>(*v);
  }
}

void ProjectModelAndQueueWire(const settings_wire::SettingsWire& w,
                              Settings& s) {
  if (w.defaultProvider.has_value()) {
    s.default_provider = w.defaultProvider;
  }
  if (w.defaultModel.has_value()) {
    s.default_model = w.defaultModel;
  }
  if (w.defaultThinkingLevel.has_value()) {
    s.default_thinking_level = w.defaultThinkingLevel;
  }
  if (w.modelThinkingLevels.has_value()) {
    s.model_thinking_levels = *w.modelThinkingLevels;
  }
  if (w.transport.has_value() &&
      (*w.transport == "auto" || *w.transport == "sse" ||
       *w.transport == "websocket" || *w.transport == "websocket-cached")) {
    s.transport = *w.transport;
  }
  if (w.steeringMode.has_value()) {
    if (auto parsed = ParseQueueMode(*w.steeringMode)) {
      s.steering_mode = *parsed;
    }
  }
  if (w.followUpMode.has_value()) {
    if (auto parsed = ParseQueueMode(*w.followUpMode)) {
      s.follow_up_mode = *parsed;
    }
  }
  if (w.theme.has_value()) {
    s.theme = w.theme;
  }
  if (w.enabledModels.has_value()) {
    s.enabled_models = *w.enabledModels;
  }
  if (w.defaultTools.has_value()) {
    s.default_tools = w.defaultTools;
  }
  if (w.thinkingBudgets.has_value()) {
    const auto& tb = *w.thinkingBudgets;
    AssignOptionalNonNeg(tb.minimal, s.thinking_budgets.minimal);
    AssignOptionalNonNeg(tb.low, s.thinking_budgets.low);
    AssignOptionalNonNeg(tb.medium, s.thinking_budgets.medium);
    AssignOptionalNonNeg(tb.high, s.thinking_budgets.high);
  }
}

void ProjectCompactionWire(const settings_wire::SettingsWire& w, Settings& s) {
  if (w.compaction.has_value()) {
    const auto& comp = *w.compaction;
    if (comp.enabled.has_value()) {
      s.compaction.enabled = *comp.enabled;
    }
    AssignNonNeg(comp.reserveTokens, s.compaction.reserve_tokens);
    AssignNonNeg(comp.keepRecentTokens, s.compaction.keep_recent_tokens);
    if (comp.modelOverrides.has_value()) {
      for (const auto& [k, val] : *comp.modelOverrides) {
        CompactionModelOverride entry;
        AssignOptionalNonNeg(val.reserveTokens, entry.reserve_tokens);
        AssignOptionalNonNeg(val.keepRecentTokens, entry.keep_recent_tokens);
        s.compaction.model_overrides[k] = entry;
      }
    }
  }
  if (w.branchSummary.has_value()) {
    const auto& bs = *w.branchSummary;
    AssignNonNeg(bs.reserveTokens, s.branch_summary.reserve_tokens);
    if (bs.skipPrompt.has_value()) {
      s.branch_summary.skip_prompt = *bs.skipPrompt;
    }
  }
}

void ProjectRetryWire(const settings_wire::SettingsWire& w, Settings& s) {
  if (!w.retry.has_value()) {
    return;
  }
  const auto& retry = *w.retry;
  if (retry.enabled.has_value()) {
    s.retry.enabled = *retry.enabled;
  }
  AssignNonNeg(retry.maxRetries, s.retry.max_retries);
  AssignNonNeg(retry.baseDelayMs, s.retry.base_delay_ms);
  AssignNonNeg(retry.maxAgentDelayMs, s.retry.max_agent_delay_ms);
  if (retry.provider.has_value()) {
    const auto& prov = *retry.provider;
    AssignOptionalNonNeg(prov.timeoutMs, s.retry.provider.timeout_ms);
    AssignOptionalNonNeg(prov.maxRetries, s.retry.provider.max_retries);
    AssignNonNeg(prov.maxRetryDelayMs, s.retry.provider.max_retry_delay_ms);
  }
}

void ProjectResourceAndShellWire(const settings_wire::SettingsWire& w,
                                 Settings& s) {
  if (w.hideThinkingBlock.has_value()) {
    s.hide_thinking_block = *w.hideThinkingBlock;
  }
  if (w.showCacheMissNotices.has_value()) {
    s.show_cache_miss_notices = *w.showCacheMissNotices;
  }
  if (w.externalEditor.has_value()) {
    s.external_editor = w.externalEditor;
  }
  if (w.shellPath.has_value()) {
    s.shell_path = ExpandTilde(*w.shellPath);
  }
  if (w.shellCommandPrefix.has_value()) {
    s.shell_command_prefix = w.shellCommandPrefix;
  }
  if (w.quietStartup.has_value()) {
    std::visit(
        [&s](const auto& v) {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, bool>) {
            s.quiet_startup = v ? "true" : "false";
          } else if constexpr (std::is_same_v<T, std::string>) {
            if (v == "header") {
              s.quiet_startup = "header";
            }
          } else {
            static_assert(kAlwaysFalse<T>,
                          "unhandled quietStartup alternative");
          }
        },
        *w.quietStartup);
  }
  if (w.defaultProjectTrust.has_value()) {
    if (auto parsed = ParseDefaultProjectTrust(*w.defaultProjectTrust)) {
      s.default_project_trust = *parsed;
    }
  }
  if (w.skills.has_value()) {
    s.skills = *w.skills;
  }
  if (w.prompts.has_value()) {
    s.prompts = *w.prompts;
  }
  if (w.themes.has_value()) {
    s.themes = *w.themes;
  }
  if (w.enableSkillCommands.has_value()) {
    s.enable_skill_commands = *w.enableSkillCommands;
  }
}

void ProjectBoolOrString(
    const std::optional<std::variant<bool, std::string>>& src,
    std::optional<std::string>& dst, bool allow_true_bool) {
  if (!src.has_value()) {
    return;
  }
  std::visit(
      [&dst, allow_true_bool](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          if (allow_true_bool) {
            dst = v ? "true" : "false";
          } else if (!v) {
            dst = "false";
          }
        } else if constexpr (std::is_same_v<T, std::string>) {
          dst = v;
        } else {
          static_assert(kAlwaysFalse<T>,
                        "unhandled bool-or-string alternative");
        }
      },
      *src);
}

void ProjectTerminalAndImageWire(const settings_wire::SettingsWire& w,
                                 Settings& s) {
  if (w.terminal.has_value()) {
    const auto& term = *w.terminal;
    if (term.showImages.has_value()) {
      s.terminal.show_images = *term.showImages;
    }
    AssignNonNeg(term.imageWidthCells, s.terminal.image_width_cells);
    if (term.clearOnShrink.has_value()) {
      s.terminal.clear_on_shrink = *term.clearOnShrink;
    }
    if (term.showTerminalProgress.has_value()) {
      s.terminal.show_terminal_progress = *term.showTerminalProgress;
    }
    ProjectBoolOrString(term.hyperlinks, s.terminal.hyperlinks,
                        /*allow_true_bool=*/true);
    ProjectBoolOrString(term.images, s.terminal.images,
                        /*allow_true_bool=*/false);
    ProjectBoolOrString(term.trueColor, s.terminal.true_color,
                        /*allow_true_bool=*/true);
  }
  if (w.images.has_value()) {
    const auto& imgs = *w.images;
    if (imgs.autoResize.has_value()) {
      s.images.auto_resize = *imgs.autoResize;
    }
    if (imgs.blockImages.has_value()) {
      s.images.block_images = *imgs.blockImages;
    }
  }
}

void ProjectUiWire(const settings_wire::SettingsWire& w, Settings& s) {
  if (w.doubleEscapeAction.has_value()) {
    s.double_escape_action = *w.doubleEscapeAction;
  }
  if (w.treeFilterMode.has_value()) {
    s.tree_filter_mode = *w.treeFilterMode;
  }
  AssignNonNeg(w.editorPaddingX, s.editor_padding_x);
  AssignNonNeg(w.outputPad, s.output_pad);
  AssignNonNeg(w.autocompleteMaxVisible, s.autocomplete_max_visible);
  if (w.showHardwareCursor.has_value()) {
    s.show_hardware_cursor = w.showHardwareCursor;
  }
  if (w.markdown.has_value()) {
    const auto& md = *w.markdown;
    if (md.codeBlockIndent.has_value()) {
      s.markdown.code_block_indent = *md.codeBlockIndent;
    }
    if (md.mermaid.has_value()) {
      s.markdown.mermaid = *md.mermaid;
    }
  }
  if (w.codemode.has_value()) {
    const auto& cm = *w.codemode;
    if (cm.mode.has_value() && (*cm.mode == "on" || *cm.mode == "only")) {
      s.codemode.mode = *cm.mode;
    }
    AssignNonNeg(cm.inlineBudget, s.codemode.inline_budget);
  }
}

void ProjectNetworkAndFullscreenWire(const settings_wire::SettingsWire& w,
                                     Settings& s) {
  if (w.sessionDir.has_value() && !w.sessionDir->empty()) {
    s.session_dir = ExpandTilde(*w.sessionDir);
  }
  if (w.httpProxy.has_value()) {
    s.http_proxy = w.httpProxy;
  }
  if (w.httpIdleTimeoutMs.has_value()) {
    std::visit(
        [&s](const auto& v) {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, double>) {
            if (auto ms = AsNonNegUint(v)) {
              s.http_idle_timeout_ms = ms;
            }
          } else if constexpr (std::is_same_v<T, std::string>) {
            if (v == "disabled") {
              s.http_idle_timeout_ms = 0;
            }
          } else {
            static_assert(kAlwaysFalse<T>,
                          "unhandled httpIdleTimeoutMs alternative");
          }
        },
        *w.httpIdleTimeoutMs);
  }
  if (w.cacheWarming.has_value()) {
    s.cache_warming = *w.cacheWarming;
  }
  if (w.tuiMode.has_value() &&
      (*w.tuiMode == "regular" || *w.tuiMode == "fullscreen")) {
    s.tui_mode = *w.tuiMode;
  }
  if (w.fullscreenExitOutput.has_value()) {
    s.fullscreen_exit_output = *w.fullscreenExitOutput;
  }
  if (w.fullscreenScrollbar.has_value()) {
    s.fullscreen_scrollbar = *w.fullscreenScrollbar;
  }
  if (w.fullscreenCopyOnSelect.has_value()) {
    s.fullscreen_copy_on_select = *w.fullscreenCopyOnSelect;
  }
  if (w.fullscreenWheelScrollLines.has_value()) {
    std::visit(
        [&s](const auto& v) {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, double>) {
            if (auto lines = AsNonNegUint(v)) {
              const std::uint64_t clamped =
                  std::clamp<std::uint64_t>(*lines, 1, 100);
              s.fullscreen_wheel_scroll_lines = std::to_string(clamped);
            }
          } else if constexpr (std::is_same_v<T, std::string>) {
            s.fullscreen_wheel_scroll_lines = v;
          } else {
            static_assert(kAlwaysFalse<T>,
                          "unhandled fullscreenWheelScrollLines alternative");
          }
        },
        *w.fullscreenWheelScrollLines);
  }
}

Settings ProjectSettingsFromWire(const settings_wire::SettingsWire& w) {
  Settings s;
  ProjectModelAndQueueWire(w, s);
  ProjectCompactionWire(w, s);
  ProjectRetryWire(w, s);
  ProjectResourceAndShellWire(w, s);
  ProjectTerminalAndImageWire(w, s);
  ProjectUiWire(w, s);
  ProjectNetworkAndFullscreenWire(w, s);
  return s;
}

Settings ProjectSettingsFromJson(
    const glz::generic& obj, const std::string& path = {},
    std::string_view scope_label = {},
    std::vector<ResourceDiagnostic>* diagnostics = nullptr) {
  return ProjectSettingsFromWire(
      DecodeSettingsWire(obj, path, scope_label, diagnostics));
}

glz::generic LoadRawSettingsFile(const std::string& path,
                                 std::string_view scope_label,
                                 std::vector<ResourceDiagnostic>& diagnostics,
                                 bool& loaded_out) {
  loaded_out = false;
  std::string read_err;
  const auto content = ReadFileIfExists(path, read_err);
  if (!read_err.empty()) {
    diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "settings",
        .path = path,
        .message = "failed to read " + std::string{scope_label} +
                   " settings.json: " + read_err,
    });
    return glz::generic::object_t{};
  }
  if (!content.has_value()) {
    return glz::generic::object_t{};
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, *content); ec) {
    diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "settings",
        .path = path,
        .message = "failed to parse " + std::string{scope_label} +
                   " settings.json: " + glz::format_error(ec, *content),
    });
    return glz::generic::object_t{};
  }
  if (!parsed.is_object()) {
    diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "settings",
        .path = path,
        .message = "invalid " + std::string{scope_label} +
                   " settings.json: expected a JSON object",
    });
    return glz::generic::object_t{};
  }
  TriageSettingsKeys(parsed, path, scope_label, diagnostics);
  loaded_out = true;
  return parsed;
}

template <typename EnsureFn>
void ApplyModelAndNetworkPatch(glz::generic::object_t& obj,
                               const UserSettingsPatch& patch,
                               EnsureFn& ensure_subobject) {
  if (patch.default_provider.has_value()) {
    obj["defaultProvider"] = *patch.default_provider;
  }
  if (patch.default_model.has_value()) {
    obj["defaultModel"] = *patch.default_model;
  }
  if (patch.default_thinking_level.has_value()) {
    obj["defaultThinkingLevel"] = *patch.default_thinking_level;
  }
  if (!patch.model_thinking_levels.empty()) {
    auto& levels_obj = ensure_subobject("modelThinkingLevels");
    for (const auto& [model_key, level_opt] : patch.model_thinking_levels) {
      if (level_opt.has_value() && !level_opt->empty()) {
        levels_obj[model_key] = *level_opt;
      } else {
        levels_obj.erase(model_key);
      }
    }
    if (levels_obj.empty()) {
      obj.erase("modelThinkingLevels");
    }
  }
  if (patch.transport.has_value()) {
    obj["transport"] = *patch.transport;
  }
  if (patch.http_idle_timeout_ms.has_value()) {
    if (*patch.http_idle_timeout_ms == 0) {
      obj["httpIdleTimeoutMs"] = std::string{"disabled"};
    } else {
      obj["httpIdleTimeoutMs"] =
          static_cast<double>(*patch.http_idle_timeout_ms);
    }
  }
  if (patch.cache_warming.has_value()) {
    obj["cacheWarming"] = *patch.cache_warming;
  }
  if (patch.clear_enabled_models) {
    obj.erase("enabledModels");
  } else if (patch.enabled_models.has_value()) {
    glz::generic::array_t arr;
    arr.reserve(patch.enabled_models->size());
    for (const std::string& m : *patch.enabled_models) {
      arr.emplace_back(m);
    }
    obj["enabledModels"] = arr;
  }
}

void ApplyDisplayAndBehaviorPatch(glz::generic::object_t& obj,
                                  const UserSettingsPatch& patch) {
  if (patch.theme.has_value()) {
    obj["theme"] = *patch.theme;
  }
  if (patch.tui_mode.has_value()) {
    obj["tuiMode"] = *patch.tui_mode;
  }
  if (patch.fullscreen_exit_output.has_value()) {
    obj["fullscreenExitOutput"] = *patch.fullscreen_exit_output;
  }
  if (patch.fullscreen_scrollbar.has_value()) {
    obj["fullscreenScrollbar"] = *patch.fullscreen_scrollbar;
  }
  if (patch.fullscreen_copy_on_select.has_value()) {
    obj["fullscreenCopyOnSelect"] = *patch.fullscreen_copy_on_select;
  }
  if (patch.fullscreen_wheel_scroll_lines.has_value()) {
    const std::string& raw_val = *patch.fullscreen_wheel_scroll_lines;
    std::uint64_t numeric = 0;
    const char* const begin = raw_val.data();
    const char* const end = begin + raw_val.size();
    const auto [ptr, ec] = std::from_chars(begin, end, numeric);
    if (raw_val != "auto" && ec == std::errc{} && ptr == end) {
      obj["fullscreenWheelScrollLines"] = static_cast<double>(numeric);
    } else {
      obj["fullscreenWheelScrollLines"] = raw_val;
    }
  }
  if (patch.hide_thinking_block.has_value()) {
    obj["hideThinkingBlock"] = *patch.hide_thinking_block;
  }
  if (patch.show_cache_miss_notices.has_value()) {
    obj["showCacheMissNotices"] = *patch.show_cache_miss_notices;
  }
  if (patch.quiet_startup.has_value()) {
    if (*patch.quiet_startup == "header") {
      obj["quietStartup"] = std::string{"header"};
    } else {
      obj["quietStartup"] = (*patch.quiet_startup == "true");
    }
  }
  if (patch.default_project_trust.has_value()) {
    obj["defaultProjectTrust"] =
        std::string{DefaultProjectTrustName(*patch.default_project_trust)};
  }
  if (patch.double_escape_action.has_value()) {
    obj["doubleEscapeAction"] = *patch.double_escape_action;
  }
  if (patch.tree_filter_mode.has_value()) {
    obj["treeFilterMode"] = *patch.tree_filter_mode;
  }
  if (patch.enable_skill_commands.has_value()) {
    obj["enableSkillCommands"] = *patch.enable_skill_commands;
  }
  if (patch.editor_padding_x.has_value()) {
    obj["editorPaddingX"] = static_cast<double>(*patch.editor_padding_x);
  }
  if (patch.output_pad.has_value()) {
    obj["outputPad"] = static_cast<double>(*patch.output_pad);
  }
  if (patch.autocomplete_max_visible.has_value()) {
    obj["autocompleteMaxVisible"] =
        static_cast<double>(*patch.autocomplete_max_visible);
  }
  if (patch.show_hardware_cursor.has_value()) {
    obj["showHardwareCursor"] = *patch.show_hardware_cursor;
  }
}

template <typename EnsureFn>
void ApplyNestedSettingsPatch(glz::generic::object_t& obj,
                              const UserSettingsPatch& patch,
                              EnsureFn& ensure_subobject) {
  if (patch.steering_mode.has_value()) {
    obj["steeringMode"] = *patch.steering_mode == QueueDeliveryMode::kAll
                              ? std::string{"all"}
                              : std::string{"one-at-a-time"};
  }
  if (patch.follow_up_mode.has_value()) {
    obj["followUpMode"] = *patch.follow_up_mode == QueueDeliveryMode::kAll
                              ? std::string{"all"}
                              : std::string{"one-at-a-time"};
  }
  if (patch.auto_compaction_enabled.has_value()) {
    ensure_subobject("compaction")["enabled"] = *patch.auto_compaction_enabled;
  }
  if (patch.auto_retry_enabled.has_value()) {
    ensure_subobject("retry")["enabled"] = *patch.auto_retry_enabled;
  }
  if (patch.show_images.has_value()) {
    ensure_subobject("terminal")["showImages"] = *patch.show_images;
  }
  if (patch.image_width_cells.has_value()) {
    ensure_subobject("terminal")["imageWidthCells"] =
        static_cast<double>(*patch.image_width_cells);
  }
  if (patch.clear_on_shrink.has_value()) {
    ensure_subobject("terminal")["clearOnShrink"] = *patch.clear_on_shrink;
  }
  if (patch.show_terminal_progress.has_value()) {
    ensure_subobject("terminal")["showTerminalProgress"] =
        *patch.show_terminal_progress;
  }
  if (patch.auto_resize_images.has_value()) {
    ensure_subobject("images")["autoResize"] = *patch.auto_resize_images;
  }
  if (patch.block_images.has_value()) {
    ensure_subobject("images")["blockImages"] = *patch.block_images;
  }
  if (patch.markdown_mermaid.has_value()) {
    ensure_subobject("markdown")["mermaid"] = *patch.markdown_mermaid;
  }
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

bool IsToolModifier(std::string_view entry) noexcept {
  return !entry.empty() && (entry.front() == '+' || entry.front() == '-');
}

std::vector<std::string> ApplyToolModifiers(
    const std::vector<std::string>& base,
    const std::vector<std::string>& entries) {
  std::vector<std::string> tools = base;
  for (const std::string& entry : entries) {
    if (!IsToolModifier(entry)) {
      continue;
    }
    const std::string name = entry.substr(1);
    if (name.empty()) {
      continue;
    }
    const auto it = std::find(tools.begin(), tools.end(), name);
    if (entry.front() == '+' && it == tools.end()) {
      tools.push_back(name);
    } else if (entry.front() == '-' && it != tools.end()) {
      tools.erase(it);
    }
  }
  return tools;
}

std::vector<std::string> ResolveDefaultTools(
    const std::vector<std::string>& entries) {
  std::vector<std::string> plain;
  for (const std::string& entry : entries) {
    if (!IsToolModifier(entry)) {
      plain.push_back(entry);
    }
  }
  std::vector<std::string> base;
  if (!plain.empty() || entries.empty()) {
    base = std::move(plain);
  } else {
    for (std::string_view name : kDefaultTools) {
      base.emplace_back(name);
    }
  }
  return ApplyToolModifiers(base, entries);
}

LoadedSettings LoadSettings(std::string_view cwd, std::string_view agent_dir,
                            bool project_trusted) {
  LoadedSettings out;
  out.user_path =
      agent_dir.empty() ? std::string{} : UserSettingsPath(agent_dir);
  out.project_path = ProjectSettingsPath(cwd);

  bool user_loaded = false;
  const glz::generic user_json =
      out.user_path.empty() ? glz::generic{glz::generic::object_t{}}
                            : LoadRawSettingsFile(out.user_path, "user",
                                                  out.diagnostics, user_loaded);
  out.user = ProjectSettingsFromJson(user_json, out.user_path, "user",
                                     &out.diagnostics);

  glz::generic project_json = glz::generic::object_t{};
  if (project_trusted) {
    project_json = LoadRawSettingsFile(out.project_path, "project",
                                       out.diagnostics, out.project_loaded);
    out.project = ProjectSettingsFromJson(project_json, out.project_path,
                                          "project", &out.diagnostics);
  }

  const glz::generic merged_json =
      project_trusted ? DeepMergeJsonObjects(user_json, project_json,
                                             /*strip_global_only=*/true)
                      : user_json;
  out.merged = ProjectSettingsFromJson(merged_json);
  return out;
}

std::optional<std::string> ReadPreTrustSessionDir(std::string_view cwd,
                                                  std::string_view agent_dir) {
  std::vector<ResourceDiagnostic> ignored;
  bool loaded = false;
  if (!cwd.empty()) {
    const glz::generic project_json = LoadRawSettingsFile(
        ProjectSettingsPath(cwd), "project", ignored, loaded);
    if (auto s = ProjectSettingsFromJson(project_json);
        s.session_dir.has_value() && !s.session_dir->empty()) {
      return s.session_dir;
    }
  }
  if (!agent_dir.empty()) {
    const glz::generic user_json = LoadRawSettingsFile(
        UserSettingsPath(agent_dir), "user", ignored, loaded);
    if (auto s = ProjectSettingsFromJson(user_json);
        s.session_dir.has_value() && !s.session_dir->empty()) {
      return s.session_dir;
    }
  }
  return std::nullopt;
}

pike::Status UpdateUserSettings(std::string_view agent_dir,
                                const UserSettingsPatch& patch) {
  if (agent_dir.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "agent directory is empty");
  }
  const std::string path = UserSettingsPath(agent_dir);
  std::error_code ec;
  fs::create_directories(fs::path{path}.parent_path(), ec);
  if (ec) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to create settings directory: " + ec.message());
  }

  glz::generic root = glz::generic::object_t{};
  std::string read_err;
  const auto raw = ReadFileIfExists(path, read_err);
  if (!read_err.empty()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to read settings.json: " + read_err);
  }
  if (raw.has_value()) {
    glz::generic parsed{};
    if (const auto parse_ec = glz::read_json(parsed, *raw); parse_ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "failed to parse existing settings.json: " +
                            glz::format_error(parse_ec, *raw));
    }
    if (!parsed.is_object()) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "invalid existing settings.json: expected JSON object");
    }
    root = std::move(parsed);
  }
  auto& obj = root.get_object();

  auto ensure_subobject = [&obj](const char* key) -> glz::generic::object_t& {
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_object()) {
      obj[key] = glz::generic::object_t{};
    }
    return obj[key].get_object();
  };

  ApplyModelAndNetworkPatch(obj, patch, ensure_subobject);
  ApplyDisplayAndBehaviorPatch(obj, patch);
  ApplyNestedSettingsPatch(obj, patch, ensure_subobject);

  std::string serialized;
  if (const auto write_ec =
          glz::write<glz::opts{.prettify = true}>(root, serialized);
      write_ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize settings.json");
  }
  serialized.push_back('\n');

  const std::string tmp_path = path + ".tmp";
  std::FILE* file = std::fopen(tmp_path.c_str(), "wb");
  if (file == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to open settings.json for writing");
  }
  const std::size_t written =
      std::fwrite(serialized.data(), 1, serialized.size(), file);
  const int closed = std::fclose(file);
  if (written != serialized.size() || closed != 0) {
    std::error_code rm_ec;
    fs::remove(tmp_path, rm_ec);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to write settings.json");
  }
  fs::rename(tmp_path, path, ec);
  if (ec) {
    std::error_code rm_ec;
    fs::remove(tmp_path, rm_ec);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to commit settings.json: " + ec.message());
  }
  return pike::Ok();
}

}  // namespace pike::config
