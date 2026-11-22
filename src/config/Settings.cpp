#include "pike/config/Settings.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kDefaultTools[] = {"read", "bash", "edit", "write"};

std::optional<std::string> ReadFileIfExists(const std::string& path,
                                            std::string& error_out) {
  std::error_code ec;
  if (!fs::exists(fs::path{path}, ec)) {
    return std::nullopt;
  }
  return detail::ReadTextFile(path, error_out, /*strip_bom=*/true);
}

const glz::generic* FindField(const glz::generic& obj, std::string_view key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto& map = obj.get_object();
  const auto it = map.find(std::string{key});
  if (it == map.end()) {
    return nullptr;
  }
  return &it->second;
}

std::optional<std::string> AsString(const glz::generic* node) {
  if (node == nullptr || !node->is_string()) {
    return std::nullopt;
  }
  return node->get_string();
}

std::optional<bool> AsBool(const glz::generic* node) {
  if (node == nullptr || !node->is_boolean()) {
    return std::nullopt;
  }
  return node->get_boolean();
}

std::optional<std::uint64_t> AsNonNegUint(const glz::generic* node) {
  if (node == nullptr || !node->is_number()) {
    return std::nullopt;
  }
  const double d = node->get_number();
  if (!std::isfinite(d) || d < 0.0) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(d);
}

std::optional<std::vector<std::string>> AsStringArray(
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

std::optional<QueueDeliveryMode> ParseQueueMode(std::string_view value) {
  if (value == "all") {
    return QueueDeliveryMode::kAll;
  }
  if (value == "one-at-a-time") {
    return QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

void MigrateRawSettingsObject(glz::generic& obj) {
  if (!obj.is_object()) {
    return;
  }
  auto& map = obj.get_object();

  // queueMode -> steeringMode
  if (map.contains("queueMode") && !map.contains("steeringMode")) {
    map["steeringMode"] = map["queueMode"];
    map.erase("queueMode");
  }

  // legacy websockets boolean -> transport enum
  if (!map.contains("transport")) {
    if (const auto it = map.find("websockets");
        it != map.end() && it->second.is_boolean()) {
      map["transport"] = it->second.get_boolean() ? std::string{"websocket"}
                                                  : std::string{"sse"};
      map.erase(it);
    }
  }

  // legacy skills object -> enableSkillCommands + skills array
  if (const auto it = map.find("skills");
      it != map.end() && it->second.is_object()) {
    const auto skills_obj = it->second;
    if (const auto enable =
            AsBool(FindField(skills_obj, "enableSkillCommands"));
        enable.has_value() && !map.contains("enableSkillCommands")) {
      map["enableSkillCommands"] = *enable;
    }
    if (const auto* custom_dirs = FindField(skills_obj, "customDirectories");
        custom_dirs != nullptr && custom_dirs->is_array() &&
        !custom_dirs->get_array().empty()) {
      map["skills"] = *custom_dirs;
    } else {
      map.erase("skills");
    }
  }

  // retry.maxDelayMs -> retry.provider.maxRetryDelayMs
  if (const auto retry_it = map.find("retry");
      retry_it != map.end() && retry_it->second.is_object()) {
    auto& retry_map = retry_it->second.get_object();
    if (const auto max_delay_it = retry_map.find("maxDelayMs");
        max_delay_it != retry_map.end() && max_delay_it->second.is_number()) {
      if (!retry_map.contains("provider") ||
          !retry_map["provider"].is_object()) {
        retry_map["provider"] = glz::generic::object_t{};
      }
      auto& provider_map = retry_map["provider"].get_object();
      if (!provider_map.contains("maxRetryDelayMs") ||
          provider_map["maxRetryDelayMs"].is_null()) {
        provider_map["maxRetryDelayMs"] = max_delay_it->second;
      }
      retry_map.erase(max_delay_it);
    }
  }
}

bool IsGlobalOnlyKey(std::string_view key) noexcept {
  return key == "defaultProjectTrust" || key == "cacheWarming" ||
         key == "deviceId" || key == "selfUpdateCommand";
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
      const auto base_tools = AsStringArray(FindField(result, "defaultTools"));
      const auto over_tools = AsStringArray(&val);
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
        out_map[key] = std::move(combined);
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

void ProjectModelAndQueueSettings(const glz::generic& obj, Settings& s) {
  if (auto v = AsString(FindField(obj, "defaultProvider"))) {
    s.default_provider = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "defaultModel"))) {
    s.default_model = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "defaultThinkingLevel"))) {
    s.default_thinking_level = std::move(*v);
  }
  if (const auto* mtl = FindField(obj, "modelThinkingLevels");
      mtl != nullptr && mtl->is_object()) {
    for (const auto& [k, v] : mtl->get_object()) {
      if (v.is_string()) {
        s.model_thinking_levels[k] = v.get_string();
      }
    }
  }
  if (auto v = AsString(FindField(obj, "transport"))) {
    if (*v == "auto" || *v == "sse" || *v == "websocket" ||
        *v == "websocket-cached") {
      s.transport = std::move(*v);
    }
  }
  if (auto v = AsString(FindField(obj, "steeringMode"))) {
    if (auto parsed = ParseQueueMode(*v)) {
      s.steering_mode = *parsed;
    }
  }
  if (auto v = AsString(FindField(obj, "followUpMode"))) {
    if (auto parsed = ParseQueueMode(*v)) {
      s.follow_up_mode = *parsed;
    }
  }
  if (auto v = AsString(FindField(obj, "theme"))) {
    s.theme = std::move(*v);
  }
  if (auto v = AsStringArray(FindField(obj, "enabledModels"))) {
    s.enabled_models = std::move(*v);
  }
  if (auto v = AsStringArray(FindField(obj, "defaultTools"))) {
    s.default_tools = std::move(*v);
  }
  if (const auto* tb = FindField(obj, "thinkingBudgets");
      tb != nullptr && tb->is_object()) {
    if (auto v = AsNonNegUint(FindField(*tb, "minimal"))) {
      s.thinking_budgets.minimal = static_cast<std::size_t>(*v);
    }
    if (auto v = AsNonNegUint(FindField(*tb, "low"))) {
      s.thinking_budgets.low = static_cast<std::size_t>(*v);
    }
    if (auto v = AsNonNegUint(FindField(*tb, "medium"))) {
      s.thinking_budgets.medium = static_cast<std::size_t>(*v);
    }
    if (auto v = AsNonNegUint(FindField(*tb, "high"))) {
      s.thinking_budgets.high = static_cast<std::size_t>(*v);
    }
  }
}

void ProjectCompactionSettings(const glz::generic& obj, Settings& s) {
  if (const auto* comp = FindField(obj, "compaction");
      comp != nullptr && comp->is_object()) {
    if (auto v = AsBool(FindField(*comp, "enabled"))) {
      s.compaction.enabled = *v;
    }
    if (auto v = AsNonNegUint(FindField(*comp, "reserveTokens"))) {
      s.compaction.reserve_tokens = static_cast<std::size_t>(*v);
    }
    if (auto v = AsNonNegUint(FindField(*comp, "keepRecentTokens"))) {
      s.compaction.keep_recent_tokens = static_cast<std::size_t>(*v);
    }
    if (const auto* ov = FindField(*comp, "modelOverrides");
        ov != nullptr && ov->is_object()) {
      for (const auto& [k, val] : ov->get_object()) {
        if (!val.is_object()) {
          continue;
        }
        CompactionModelOverride entry;
        if (auto r = AsNonNegUint(FindField(val, "reserveTokens"))) {
          entry.reserve_tokens = static_cast<std::size_t>(*r);
        }
        if (auto kr = AsNonNegUint(FindField(val, "keepRecentTokens"))) {
          entry.keep_recent_tokens = static_cast<std::size_t>(*kr);
        }
        s.compaction.model_overrides[k] = entry;
      }
    }
  }
  if (const auto* bs = FindField(obj, "branchSummary");
      bs != nullptr && bs->is_object()) {
    if (auto v = AsNonNegUint(FindField(*bs, "reserveTokens"))) {
      s.branch_summary.reserve_tokens = static_cast<std::size_t>(*v);
    }
    if (auto v = AsBool(FindField(*bs, "skipPrompt"))) {
      s.branch_summary.skip_prompt = *v;
    }
  }
}

void ProjectRetrySettings(const glz::generic& obj, Settings& s) {
  const auto* retry = FindField(obj, "retry");
  if (retry == nullptr || !retry->is_object()) {
    return;
  }
  if (auto v = AsBool(FindField(*retry, "enabled"))) {
    s.retry.enabled = *v;
  }
  if (auto v = AsNonNegUint(FindField(*retry, "maxRetries"))) {
    s.retry.max_retries = static_cast<std::uint32_t>(*v);
  }
  if (auto v = AsNonNegUint(FindField(*retry, "baseDelayMs"))) {
    s.retry.base_delay_ms = *v;
  }
  if (auto v = AsNonNegUint(FindField(*retry, "maxAgentDelayMs"))) {
    s.retry.max_agent_delay_ms = *v;
  }
  if (const auto* prov = FindField(*retry, "provider");
      prov != nullptr && prov->is_object()) {
    if (auto v = AsNonNegUint(FindField(*prov, "timeoutMs"))) {
      s.retry.provider.timeout_ms = v;
    }
    if (auto v = AsNonNegUint(FindField(*prov, "maxRetries"))) {
      s.retry.provider.max_retries = static_cast<std::uint32_t>(*v);
    }
    if (auto v = AsNonNegUint(FindField(*prov, "maxRetryDelayMs"))) {
      s.retry.provider.max_retry_delay_ms = *v;
    }
  }
}

void ProjectResourceAndShellSettings(const glz::generic& obj, Settings& s) {
  if (auto v = AsBool(FindField(obj, "hideThinkingBlock"))) {
    s.hide_thinking_block = *v;
  }
  if (auto v = AsBool(FindField(obj, "showCacheMissNotices"))) {
    s.show_cache_miss_notices = *v;
  }
  if (auto v = AsString(FindField(obj, "externalEditor"))) {
    s.external_editor = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "shellPath"))) {
    s.shell_path = ExpandTilde(*v);
  }
  if (auto v = AsString(FindField(obj, "shellCommandPrefix"))) {
    s.shell_command_prefix = std::move(*v);
  }
  if (const auto* qs = FindField(obj, "quietStartup")) {
    if (qs->is_boolean()) {
      s.quiet_startup = qs->get_boolean() ? "true" : "false";
    } else if (qs->is_string() && qs->get_string() == "header") {
      s.quiet_startup = "header";
    }
  }
  if (auto v = AsString(FindField(obj, "defaultProjectTrust"))) {
    if (auto parsed = ParseDefaultProjectTrust(*v)) {
      s.default_project_trust = *parsed;
    }
  }
  if (auto v = AsStringArray(FindField(obj, "skills"))) {
    s.skills = std::move(*v);
  }
  if (auto v = AsStringArray(FindField(obj, "prompts"))) {
    s.prompts = std::move(*v);
  }
  if (auto v = AsStringArray(FindField(obj, "themes"))) {
    s.themes = std::move(*v);
  }
  if (auto v = AsBool(FindField(obj, "enableSkillCommands"))) {
    s.enable_skill_commands = *v;
  }
}

std::optional<std::string> AsBoolOrString(const glz::generic* node) {
  if (node == nullptr) {
    return std::nullopt;
  }
  if (node->is_boolean()) {
    return node->get_boolean() ? std::string{"true"} : std::string{"false"};
  }
  if (node->is_string()) {
    return node->get_string();
  }
  return std::nullopt;
}

void ProjectTerminalAndImageSettings(const glz::generic& obj, Settings& s) {
  if (const auto* term = FindField(obj, "terminal");
      term != nullptr && term->is_object()) {
    if (auto v = AsBool(FindField(*term, "showImages"))) {
      s.terminal.show_images = *v;
    }
    if (auto v = AsNonNegUint(FindField(*term, "imageWidthCells"))) {
      s.terminal.image_width_cells = static_cast<std::uint32_t>(*v);
    }
    if (auto v = AsBool(FindField(*term, "clearOnShrink"))) {
      s.terminal.clear_on_shrink = *v;
    }
    if (auto v = AsBool(FindField(*term, "showTerminalProgress"))) {
      s.terminal.show_terminal_progress = *v;
    }
    if (auto v = AsBoolOrString(FindField(*term, "hyperlinks"))) {
      s.terminal.hyperlinks = std::move(*v);
    }
    if (const auto* img = FindField(*term, "images")) {
      if (img->is_boolean() && !img->get_boolean()) {
        s.terminal.images = "false";
      } else if (img->is_string()) {
        s.terminal.images = img->get_string();
      }
    }
    if (auto v = AsBoolOrString(FindField(*term, "trueColor"))) {
      s.terminal.true_color = std::move(*v);
    }
  }
  if (const auto* imgs = FindField(obj, "images");
      imgs != nullptr && imgs->is_object()) {
    if (auto v = AsBool(FindField(*imgs, "autoResize"))) {
      s.images.auto_resize = *v;
    }
    if (auto v = AsBool(FindField(*imgs, "blockImages"))) {
      s.images.block_images = *v;
    }
  }
}

void ProjectUiSettings(const glz::generic& obj, Settings& s) {
  if (auto v = AsString(FindField(obj, "doubleEscapeAction"))) {
    s.double_escape_action = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "treeFilterMode"))) {
    s.tree_filter_mode = std::move(*v);
  }
  if (auto v = AsNonNegUint(FindField(obj, "editorPaddingX"))) {
    s.editor_padding_x = static_cast<std::uint32_t>(*v);
  }
  if (auto v = AsNonNegUint(FindField(obj, "outputPad"))) {
    s.output_pad = static_cast<std::uint32_t>(*v);
  }
  if (auto v = AsNonNegUint(FindField(obj, "autocompleteMaxVisible"))) {
    s.autocomplete_max_visible = static_cast<std::uint32_t>(*v);
  }
  if (auto v = AsBool(FindField(obj, "showHardwareCursor"))) {
    s.show_hardware_cursor = v;
  }
  if (const auto* md = FindField(obj, "markdown");
      md != nullptr && md->is_object()) {
    if (auto v = AsString(FindField(*md, "codeBlockIndent"))) {
      s.markdown.code_block_indent = std::move(*v);
    }
    if (auto v = AsString(FindField(*md, "mermaid"))) {
      s.markdown.mermaid = std::move(*v);
    }
  }
  if (const auto* cm = FindField(obj, "codemode");
      cm != nullptr && cm->is_object()) {
    if (auto v = AsString(FindField(*cm, "mode"))) {
      if (*v == "on" || *v == "only") {
        s.codemode.mode = std::move(*v);
      }
    }
    if (auto v = AsNonNegUint(FindField(*cm, "inlineBudget"))) {
      s.codemode.inline_budget = static_cast<std::size_t>(*v);
    }
  }
}

void ProjectNetworkAndFullscreenSettings(const glz::generic& obj, Settings& s) {
  if (auto v = AsString(FindField(obj, "sessionDir"))) {
    if (!v->empty()) {
      s.session_dir = ExpandTilde(*v);
    }
  }
  if (auto v = AsString(FindField(obj, "httpProxy"))) {
    s.http_proxy = std::move(*v);
  }
  if (const auto* idle = FindField(obj, "httpIdleTimeoutMs")) {
    if (idle->is_string() && idle->get_string() == "disabled") {
      s.http_idle_timeout_ms = 0;
    } else if (auto v = AsNonNegUint(idle)) {
      s.http_idle_timeout_ms = v;
    }
  }
  if (auto v = AsString(FindField(obj, "cacheWarming"))) {
    s.cache_warming = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "tuiMode"))) {
    if (*v == "regular" || *v == "fullscreen") {
      s.tui_mode = std::move(*v);
    }
  }
  if (auto v = AsString(FindField(obj, "fullscreenExitOutput"))) {
    s.fullscreen_exit_output = std::move(*v);
  }
  if (auto v = AsString(FindField(obj, "fullscreenScrollbar"))) {
    s.fullscreen_scrollbar = std::move(*v);
  }
  if (auto v = AsBool(FindField(obj, "fullscreenCopyOnSelect"))) {
    s.fullscreen_copy_on_select = *v;
  }
  if (const auto* wsl = FindField(obj, "fullscreenWheelScrollLines")) {
    if (wsl->is_string()) {
      s.fullscreen_wheel_scroll_lines = wsl->get_string();
    } else if (auto v = AsNonNegUint(wsl)) {
      const std::uint64_t clamped = std::clamp<std::uint64_t>(*v, 1, 100);
      s.fullscreen_wheel_scroll_lines = std::to_string(clamped);
    }
  }
}

Settings ProjectSettingsFromJson(const glz::generic& obj) {
  Settings s;
  if (!obj.is_object()) {
    return s;
  }
  ProjectModelAndQueueSettings(obj, s);
  ProjectCompactionSettings(obj, s);
  ProjectRetrySettings(obj, s);
  ProjectResourceAndShellSettings(obj, s);
  ProjectTerminalAndImageSettings(obj, s);
  ProjectUiSettings(obj, s);
  ProjectNetworkAndFullscreenSettings(obj, s);
  return s;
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
  MigrateRawSettingsObject(parsed);
  loaded_out = true;
  return parsed;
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
  out.user = ProjectSettingsFromJson(user_json);

  glz::generic project_json = glz::generic::object_t{};
  if (project_trusted) {
    project_json = LoadRawSettingsFile(out.project_path, "project",
                                       out.diagnostics, out.project_loaded);
    out.project = ProjectSettingsFromJson(project_json);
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
    if (auto dir = AsString(FindField(project_json, "sessionDir"));
        dir.has_value() && !dir->empty()) {
      return ExpandTilde(*dir);
    }
  }
  if (!agent_dir.empty()) {
    const glz::generic user_json = LoadRawSettingsFile(
        UserSettingsPath(agent_dir), "user", ignored, loaded);
    if (auto dir = AsString(FindField(user_json, "sessionDir"));
        dir.has_value() && !dir->empty()) {
      return ExpandTilde(*dir);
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
  if (auto raw = ReadFileIfExists(path, read_err); raw.has_value()) {
    glz::generic parsed{};
    if (!glz::read_json(parsed, *raw) && parsed.is_object()) {
      root = std::move(parsed);
    }
  }
  auto& obj = root.get_object();

  auto ensure_subobject = [&obj](const char* key) -> glz::generic::object_t& {
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_object()) {
      obj[key] = glz::generic::object_t{};
    }
    return obj[key].get_object();
  };

  if (patch.theme.has_value()) {
    obj["theme"] = *patch.theme;
  }
  if (patch.default_thinking_level.has_value()) {
    obj["defaultThinkingLevel"] = *patch.default_thinking_level;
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
    obj["fullscreenWheelScrollLines"] = *patch.fullscreen_wheel_scroll_lines;
  }
  if (patch.hide_thinking_block.has_value()) {
    obj["hideThinkingBlock"] = *patch.hide_thinking_block;
  }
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
  if (patch.clear_on_shrink.has_value()) {
    ensure_subobject("terminal")["clearOnShrink"] = *patch.clear_on_shrink;
  }
  if (patch.show_hardware_cursor.has_value()) {
    obj["showHardwareCursor"] = *patch.show_hardware_cursor;
  }
  if (patch.enabled_models.has_value()) {
    glz::generic::array_t arr;
    arr.reserve(patch.enabled_models->size());
    for (const std::string& m : *patch.enabled_models) {
      arr.emplace_back(m);
    }
    obj["enabledModels"] = std::move(arr);
  }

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
