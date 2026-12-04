#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Task.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

using Settings = pike::config::Settings;
using TuiSettings = pike::config::TuiSettings;
using TerminalSettings = pike::config::TerminalSettings;
using ImageSettings = pike::config::ImageSettings;
using MarkdownSettings = pike::config::MarkdownSettings;
using Patch = pike::config::UserSettingsPatch;

template <typename T, std::size_t N>
T CycleIn(const T& current, const std::array<T, N>& values) {
  for (std::size_t i = 0; i < N; ++i) {
    if (current == values[i]) return values[(i + 1) % N];
  }
  return values[0];
}

std::string BoolStr(bool v) { return v ? "true" : "false"; }

std::string FormatHttpIdleTimeout(std::optional<std::uint64_t> ms) {
  if (!ms) return "5 min";
  switch (*ms) {
    case 0:
      return "disabled";
    case 30000:
      return "30 sec";
    case 60000:
      return "1 min";
    case 120000:
      return "2 min";
    case 300000:
      return "5 min";
    default:
      return std::to_string(*ms / 1000) + " sec";
  }
}

std::string TrustLabel(pike::config::DefaultProjectTrust t) noexcept {
  switch (t) {
    case pike::config::DefaultProjectTrust::kAsk:
      return "Ask";
    case pike::config::DefaultProjectTrust::kAlways:
      return "Always trust";
    case pike::config::DefaultProjectTrust::kNever:
      return "Never trust";
  }
  return "Ask";
}

std::vector<std::string> CollectThemeNames(
    const std::vector<pike::config::ThemeResource>& custom) {
  std::vector<std::string> names{"system", "dark", "light"};
  std::vector<std::string> extras;
  for (const auto& t : custom) {
    if (!t.name.empty() && t.name != "system" && t.name != "dark" &&
        t.name != "light" &&
        std::find(extras.begin(), extras.end(), t.name) == extras.end()) {
      extras.push_back(t.name);
    }
  }
  std::sort(extras.begin(), extras.end());
  names.insert(names.end(), extras.begin(), extras.end());
  return names;
}

std::string FormatProbeSummary(const pike::ai::ProviderProbeResult& r) {
  return "HTTP " + std::to_string(r.http_status) + " · " +
         std::to_string(r.model_count) +
         (r.model_count == 1 ? " model" : " models") + " (" +
         std::to_string(r.latency_ms) + "ms)";
}

std::string ExtractProbeFailure(
    const pike::Result<pike::ai::ProviderProbeResult>& res) {
  if (!res) {
    return res.error().message.empty()
               ? std::string{pike::ErrorCodeName(res.error().code)}
               : res.error().message;
  }
  if (!res->error_message.empty()) return res->error_message;
  return res->http_status > 0 ? ("HTTP " + std::to_string(res->http_status))
                              : "unreachable";
}

// ---- Declarative Settings Descriptor Table --------------------------------

struct SettingReadCtx {
  const Settings& s;
  const pike::session::ReadModelBase& base;
  const DifferentialRenderer& renderer;
  const TerminalCapabilities& caps;
  const OverlayEngine& overlays;
  std::string_view active_theme;
  bool hide_thinking;
};

struct SettingCycleOutcome {
  Patch patch{};
  std::string status{};
  std::function<void()> apply_local{};
  bool redraw_transcript{false};
  bool refresh_header{false};
  std::optional<TuiMode> new_tui_mode{};
  std::optional<bool> new_hide_thinking{};
  std::optional<bool> new_hw_cursor{};
  std::optional<bool> new_clear_on_shrink{};
  std::optional<int> new_autocomplete_max{};
};

struct SettingMutCtx {
  const Settings& s;
  Settings& local;
  const pike::session::ReadModelBase& base;
  DifferentialRenderer& renderer;
  pike::frontend::SessionChannel& channel;
  const TerminalCapabilities& caps;
  const OverlayEngine& overlays;
  bool hide_thinking;
};

struct SettingDescriptor {
  std::string_view key;
  std::string_view label;
  std::string_view description;
  std::string (*get_value)(const SettingReadCtx&);
  void (*cycle)(SettingMutCtx&, SettingCycleOutcome&);
};

template <typename M>
struct MemberOwner;
template <typename O, typename T>
struct MemberOwner<T O::*> {
  using Type = O;
};

template <typename Owner, typename S>
decltype(auto) SubStruct(S& s) {
  if constexpr (std::is_same_v<Owner, Settings>)
    return (s);
  else if constexpr (std::is_same_v<Owner, TuiSettings>)
    return (s.tui);
  else if constexpr (std::is_same_v<Owner, TerminalSettings>)
    return (s.tui.terminal);
  else if constexpr (std::is_same_v<Owner, ImageSettings>)
    return (s.tui.images);
  else if constexpr (std::is_same_v<Owner, MarkdownSettings>)
    return (s.tui.markdown);
  else
    static_assert(false, "unsupported settings owner");
}

template <auto Mem, auto PatchMem, bool Redraw = false>
SettingDescriptor BoolField(std::string_view key, std::string_view label,
                            std::string_view desc) {
  using O = typename MemberOwner<decltype(Mem)>::Type;
  return {
      key, label, desc,
      [](const SettingReadCtx& c) { return BoolStr(SubStruct<O>(c.s).*Mem); },
      [](SettingMutCtx& c, SettingCycleOutcome& o) {
        const bool next = !(SubStruct<O>(c.s).*Mem);
        o.patch.*PatchMem = next;
        o.redraw_transcript = Redraw;
        o.status = BoolStr(next);
        o.apply_local = [&loc = c.local, next]() {
          SubStruct<O>(loc).*Mem = next;
        };
      }};
}

template <auto Mem, auto PatchMem, const auto& Values, bool Redraw = false,
          bool Header = false,
          void (*OnLocal)(DifferentialRenderer&, const std::string&) = nullptr>
SettingDescriptor CycleStrField(std::string_view key, std::string_view label,
                                std::string_view desc) {
  using O = typename MemberOwner<decltype(Mem)>::Type;
  return {key, label, desc,
          [](const SettingReadCtx& c) { return SubStruct<O>(c.s).*Mem; },
          [](SettingMutCtx& c, SettingCycleOutcome& o) {
            const std::string next{
                CycleIn(std::string_view{SubStruct<O>(c.s).*Mem}, Values)};
            o.patch.*PatchMem = next;
            o.redraw_transcript = Redraw;
            o.refresh_header = Header;
            o.status = next;
            o.apply_local = [&loc = c.local, &r = c.renderer, next]() {
              SubStruct<O>(loc).*Mem = next;
              if constexpr (OnLocal != nullptr)
                OnLocal(r, next);
              else
                (void)r;
            };
          }};
}

template <auto Mem, auto PatchMem, const auto& Values, bool Redraw = false>
SettingDescriptor CycleUintField(std::string_view key, std::string_view label,
                                 std::string_view desc) {
  using O = typename MemberOwner<decltype(Mem)>::Type;
  return {key, label, desc,
          [](const SettingReadCtx& c) {
            return std::to_string(SubStruct<O>(c.s).*Mem);
          },
          [](SettingMutCtx& c, SettingCycleOutcome& o) {
            const std::uint32_t next = CycleIn(SubStruct<O>(c.s).*Mem, Values);
            o.patch.*PatchMem = next;
            o.redraw_transcript = Redraw;
            o.status = std::to_string(next);
            o.apply_local = [&loc = c.local, next]() {
              SubStruct<O>(loc).*Mem = next;
            };
          }};
}

template <auto BaseMem, auto PatchMem, typename Cmd>
SettingDescriptor SessionBoolField(std::string_view key, std::string_view label,
                                   std::string_view desc) {
  return {
      key, label, desc,
      [](const SettingReadCtx& c) { return BoolStr(c.base.*BaseMem); },
      [](SettingMutCtx& c, SettingCycleOutcome& o) {
        const bool next = !(c.base.*BaseMem);
        o.patch.*PatchMem = next;
        o.status = BoolStr(next);
        o.apply_local = [&ch = c.channel, next]() {
          (void)ch.Submit(pike::session::SessionCommand{Cmd{.enabled = next}});
        };
      }};
}

template <auto BaseMem, auto PatchMem, auto CmdMem>
SettingDescriptor QueueModeField(std::string_view key, std::string_view label,
                                 std::string_view desc) {
  return {key, label, desc,
          [](const SettingReadCtx& c) { return c.base.*BaseMem; },
          [](SettingMutCtx& c, SettingCycleOutcome& o) {
            const auto next = (c.base.*BaseMem) == "all"
                                  ? pike::config::QueueDeliveryMode::kOneAtATime
                                  : pike::config::QueueDeliveryMode::kAll;
            o.patch.*PatchMem = next;
            o.status = std::string{pike::config::QueueDeliveryModeName(next)};
            o.apply_local = [&ch = c.channel, next]() {
              pike::session::SetQueueMode cmd;
              cmd.*CmdMem = next;
              (void)ch.Submit(pike::session::SessionCommand{cmd});
            };
          }};
}

constexpr std::array<std::string_view, 3> kScrollbarModes = {"auto", "always",
                                                             "hidden"};
constexpr std::array<std::string_view, 6> kWheelLines = {"auto", "1", "2",
                                                         "3",    "5", "10"};
constexpr std::array<std::string_view, 3> kMermaidModes = {"off", "final",
                                                           "streaming"};
constexpr std::array<std::string_view, 3> kQuietModes = {"false", "true",
                                                         "header"};
constexpr std::array<std::string_view, 3> kDoubleEscModes = {"tree", "fork",
                                                             "none"};
constexpr std::array<std::string_view, 5> kTreeFilterModes = {
    "default", "no_tools", "user_only", "labeled_only", "all"};
constexpr std::array<std::string_view, 2> kExitOutputs = {"transcript",
                                                          "resume_hint"};
constexpr std::array<std::uint32_t, 3> kImageWidths = {60u, 80u, 120u};
constexpr std::array<std::uint32_t, 4> kEditorPads = {0u, 1u, 2u, 3u};
constexpr std::array<std::uint32_t, 2> kOutputPads = {0u, 1u};
constexpr std::array<std::uint32_t, 6> kAutocompleteMaxes = {3u,  5u,  7u,
                                                             10u, 15u, 20u};
constexpr std::array<std::uint64_t, 5> kHttpTimeouts = {
    30000ULL, 60000ULL, 120000ULL, 300000ULL, 0ULL};
constexpr std::array<pike::config::DefaultProjectTrust, 3> kTrustDefaults = {
    pike::config::DefaultProjectTrust::kAsk,
    pike::config::DefaultProjectTrust::kAlways,
    pike::config::DefaultProjectTrust::kNever};

void ApplyExitOutputLocal(DifferentialRenderer& r, const std::string& v) {
  r.SetExitOutput(ParseExitOutput(v));
}
void ApplyScrollbarLocal(DifferentialRenderer& r, const std::string& v) {
  r.viewport().SetScrollbarMode(ParseScrollbarMode(v));
}
void ApplyWheelLocal(DifferentialRenderer& r, const std::string& v) {
  r.viewport().SetWheelScrollLines(ParseWheelScrollLines(v));
}

const std::array<SettingDescriptor, 31>& SettingDescriptors() {
  static const std::array<SettingDescriptor, 31> kDescs = {{
      {"theme", "Theme", "Color theme for the interface",
       [](const SettingReadCtx& c) { return std::string{c.active_theme}; },
       nullptr},
      {"model_thinking_levels", "Default thinking level per model",
       "Override the default thinking level for specific models",
       [](const SettingReadCtx& c) {
         return c.s.tui.model_thinking_levels.empty()
                    ? "none"
                    : (std::to_string(c.s.tui.model_thinking_levels.size()) +
                       " configured");
       },
       nullptr},
      {"default_thinking", "Thinking level",
       "Reasoning level for models that support extended thinking",
       [](const SettingReadCtx& c) { return c.base.thinking_level; }, nullptr},
      SessionBoolField<&pike::session::ReadModelBase::auto_compaction_enabled,
                       &Patch::auto_compaction_enabled,
                       pike::session::SetAutoCompaction>(
          "auto_compaction", "Auto-compact",
          "Automatically compact context when it gets too large"),
      SessionBoolField<&pike::session::ReadModelBase::auto_retry_enabled,
                       &Patch::auto_retry_enabled, pike::session::SetAutoRetry>(
          "auto_retry", "Auto retry",
          "Automatically retry transient provider errors with backoff"),
      QueueModeField<&pike::session::ReadModelBase::steering_mode,
                     &Patch::steering_mode,
                     &pike::session::SetQueueMode::steering_mode>(
          "steering_mode", "Steering mode",
          "Enter while streaming queues steering messages ('one_at_a_time' or "
          "'all')"),
      QueueModeField<&pike::session::ReadModelBase::follow_up_mode,
                     &Patch::follow_up_mode,
                     &pike::session::SetQueueMode::follow_up_mode>(
          "follow_up_mode", "Follow-up mode",
          "Alt+Enter queues follow-up messages until agent stops "
          "('one_at_a_time' or 'all')"),
      {"http_idle_timeout_ms", "HTTP idle timeout",
       "Maximum idle gap while waiting for HTTP headers or body chunks",
       [](const SettingReadCtx& c) {
         return FormatHttpIdleTimeout(c.s.http_idle_timeout_ms);
       },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         const auto next = CycleIn(c.s.http_idle_timeout_ms.value_or(300000ULL),
                                   kHttpTimeouts);
         o.patch.http_idle_timeout_ms = next;
         o.status = FormatHttpIdleTimeout(next);
         o.apply_local = [&loc = c.local, next]() {
           loc.http_idle_timeout_ms = next;
         };
       }},
      {"hide_thinking_block", "Hide thinking",
       "Hide thinking blocks in assistant responses",
       [](const SettingReadCtx& c) { return BoolStr(c.hide_thinking); },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         o.new_hide_thinking = !c.hide_thinking;
         o.patch.hide_thinking_block = o.new_hide_thinking;
         o.redraw_transcript = true;
         o.status = BoolStr(*o.new_hide_thinking);
       }},
      CycleStrField<&MarkdownSettings::mermaid, &Patch::markdown_mermaid,
                    kMermaidModes, /*Redraw=*/true>(
          "markdown_mermaid", "Mermaid diagrams",
          "Render Mermaid code blocks as Unicode diagrams"),
      BoolField<&TuiSettings::show_cache_miss_notices,
                &Patch::show_cache_miss_notices>(
          "show_cache_miss_notices", "Cache miss notices",
          "Show transcript notices for cache costs and recovery diagnostics"),
      CycleStrField<&TuiSettings::quiet_startup, &Patch::quiet_startup,
                    kQuietModes, /*Redraw=*/false, /*Header=*/true>(
          "quiet_startup", "Quiet startup",
          "Disable verbose printing at startup (header: keep startup header)"),
      {"default_project_trust", "Default project trust",
       "Fallback behavior when no saved trust decision applies",
       [](const SettingReadCtx& c) {
         return TrustLabel(c.s.default_project_trust);
       },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         const auto next = CycleIn(c.s.default_project_trust, kTrustDefaults);
         o.patch.default_project_trust = next;
         o.status = TrustLabel(next);
         o.apply_local = [&loc = c.local, next]() {
           loc.default_project_trust = next;
         };
       }},
      CycleStrField<&TuiSettings::double_escape_action,
                    &Patch::double_escape_action, kDoubleEscModes>(
          "double_escape_action", "Double-escape action",
          "Action when pressing Escape twice with empty editor"),
      CycleStrField<&TuiSettings::tree_filter_mode, &Patch::tree_filter_mode,
                    kTreeFilterModes>("tree_filter_mode", "Tree filter mode",
                                      "Default filter when opening /tree"),
      BoolField<&TuiSettings::enable_skill_commands,
                &Patch::enable_skill_commands>(
          "enable_skill_commands", "Skill commands",
          "Register skills as /skill:name commands"),
      BoolField<&TerminalSettings::show_images, &Patch::show_images,
                /*Redraw=*/true>("show_images", "Show images",
                                 "Render images inline in terminal"),
      CycleUintField<&TerminalSettings::image_width_cells,
                     &Patch::image_width_cells, kImageWidths, /*Redraw=*/true>(
          "image_width_cells", "Image width",
          "Preferred inline image width in terminal cells"),
      BoolField<&ImageSettings::auto_resize, &Patch::auto_resize_images>(
          "auto_resize_images", "Auto-resize images",
          "Resize large images to 2000x2000 max for model compatibility"),
      BoolField<&ImageSettings::block_images, &Patch::block_images>(
          "block_images", "Block images",
          "Prevent images from being sent to LLM providers"),
      {"show_hardware_cursor", "Show hardware cursor",
       "Use the terminal cursor instead of Pike's drawn cursor",
       [](const SettingReadCtx& c) { return BoolStr(c.caps.hardware_cursor); },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         o.new_hw_cursor = !c.caps.hardware_cursor;
         o.patch.show_hardware_cursor = o.new_hw_cursor;
         o.status = BoolStr(*o.new_hw_cursor);
       }},
      CycleUintField<&TuiSettings::editor_padding_x, &Patch::editor_padding_x,
                     kEditorPads>("editor_padding_x", "Editor padding",
                                  "Horizontal padding for input editor (0-3)"),
      CycleUintField<&TuiSettings::output_pad, &Patch::output_pad, kOutputPads,
                     /*Redraw=*/true>(
          "output_pad", "Output padding",
          "Horizontal padding for messages, tool output, and command output"),
      {"autocomplete_max_visible", "Autocomplete max items",
       "Max visible items in autocomplete dropdown (3-20)",
       [](const SettingReadCtx& c) {
         return std::to_string(c.overlays.AutocompleteMaxVisible());
       },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         const auto next = CycleIn(
             static_cast<std::uint32_t>(c.overlays.AutocompleteMaxVisible()),
             kAutocompleteMaxes);
         o.new_autocomplete_max = static_cast<int>(next);
         o.patch.autocomplete_max_visible = next;
         o.status = std::to_string(next);
       }},
      {"clear_on_shrink", "Clear on shrink",
       "Clear empty rows when content shrinks (may cause flicker)",
       [](const SettingReadCtx& c) { return BoolStr(c.caps.clear_on_shrink); },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         o.new_clear_on_shrink = !c.caps.clear_on_shrink;
         o.patch.clear_on_shrink = o.new_clear_on_shrink;
         o.status = BoolStr(*o.new_clear_on_shrink);
       }},
      BoolField<&TerminalSettings::show_terminal_progress,
                &Patch::show_terminal_progress>(
          "show_terminal_progress", "Terminal progress",
          "Show OSC 9;4 progress indicators in the terminal tab bar"),
      {"tui_mode", "TUI mode",
       "Interface layout; regular mode uses the terminal's normal scrollback",
       [](const SettingReadCtx& c) {
         return std::string{c.renderer.mode() == TuiMode::kFullscreen
                                ? "fullscreen"
                                : "regular"};
       },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         const TuiMode next = c.renderer.mode() == TuiMode::kFullscreen
                                  ? TuiMode::kRegular
                                  : TuiMode::kFullscreen;
         const std::string str =
             next == TuiMode::kFullscreen ? "fullscreen" : "regular";
         o.new_tui_mode = next;
         o.patch.tui_mode = str;
         o.status = str;
         o.apply_local = [&loc = c.local, str]() { loc.tui.mode = str; };
       }},
      CycleStrField<&TuiSettings::fullscreen_exit_output,
                    &Patch::fullscreen_exit_output, kExitOutputs, false, false,
                    ApplyExitOutputLocal>(
          "fullscreen_exit_output", "Fullscreen exit output",
          "Print the transcript or resume hint when exiting fullscreen mode"),
      CycleStrField<&TuiSettings::fullscreen_scrollbar,
                    &Patch::fullscreen_scrollbar, kScrollbarModes, false, false,
                    ApplyScrollbarLocal>(
          "fullscreen_scrollbar", "Fullscreen scrollbar",
          "Scrollbar behavior in fullscreen mode"),
      {"fullscreen_copy_on_select", "Fullscreen copy on select",
       "Automatically copy selected text in fullscreen mode",
       [](const SettingReadCtx& c) {
         return BoolStr(c.renderer.viewport().copy_on_select());
       },
       [](SettingMutCtx& c, SettingCycleOutcome& o) {
         const bool next = !c.renderer.viewport().copy_on_select();
         o.patch.fullscreen_copy_on_select = next;
         o.status = BoolStr(next);
         o.apply_local = [&loc = c.local, &r = c.renderer, next]() {
           loc.tui.fullscreen_copy_on_select = next;
           r.viewport().SetCopyOnSelect(next);
         };
       }},
      CycleStrField<&TuiSettings::fullscreen_wheel_scroll_lines,
                    &Patch::fullscreen_wheel_scroll_lines, kWheelLines, false,
                    false, ApplyWheelLocal>(
          "fullscreen_wheel_scroll_lines", "Fullscreen wheel scrolling",
          "Lines per mouse-wheel event in fullscreen mode; 'auto' scales "
          "velocity"),
  }};
  return kDescs;
}

std::string ExecuteJobsSlash(const pike::session::ReadModelBase& base,
                             pike::frontend::SessionChannel& channel,
                             std::string_view argument) {
  const std::string arg = TrimAscii(argument);
  if (arg.empty() || arg == "list") {
    if (base.active_background_jobs.empty()) return "no active background jobs";
    std::string out = "bg jobs: ";
    for (std::size_t i = 0; i < base.active_background_jobs.size(); ++i) {
      if (i > 0) out += ", ";
      const auto& job = base.active_background_jobs[i];
      out += job.job_id;
      if (!job.display_command.empty()) {
        out += " (" + SanitizeUntrustedOneLine(job.display_command) + ")";
      }
    }
    return out;
  }
  if (arg == "stop" || arg == "stop all" || arg.starts_with("stop ")) {
    const std::string target = arg.size() > 5 ? TrimAscii(arg.substr(5)) : "";
    const std::string job_id = target == "all" ? "" : target;
    auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::StopBackgroundJob{.job_id = job_id}});
    if (!res) return ResultMessage(res.error());
    return job_id.empty() ? "stopping all background jobs"
                          : ("stopping background job " + job_id);
  }
  return "usage: /jobs [list | stop <job_id|all>]";
}

}  // namespace

// ---- Shared Command/Settings Helpers --------------------------------------

bool TuiController::SubmitCmd(pike::session::SessionCommand cmd) {
  if (auto r = channel_.Submit(cmd); !r) {
    SetPersistentStatus(ResultMessage(r.error()));
    return false;
  }
  return true;
}

void TuiController::SubmitCmdAndRender(pike::session::SessionCommand cmd) {
  (void)SubmitCmd(std::move(cmd));
  Render();
}

bool TuiController::PersistSettings(Patch patch,
                                    const std::function<void()>& apply_local) {
  if (!base_.resources.config_dir.empty()) {
    return SubmitCmd(
        pike::session::UpdateUserSettings{.patch = std::move(patch)});
  }
  if (apply_local) apply_local();
  return true;
}

void TuiController::ApplyResolvedTheme(std::string_view selector,
                                       bool full_redraw,
                                       std::string* diag_out) {
  theme_ =
      Theme::Resolve(selector, base_.resources.themes, terminal_colors_,
                     caps_.true_color, diag_out, terminal_appearance_hint_);
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  if (full_redraw) renderer_.RequestFullRedraw();
}

std::pair<std::string, std::string> TuiController::CurrentProviderAndModel()
    const {
  if (const auto info = CurrentModelInfo()) return {info->provider, info->id};
  return {std::string{CurrentProviderName()},
          std::string{CurrentActiveModel()}};
}

// ---- Interactive Model / Thinking / Theme / Settings Actions --------------

void TuiController::DequeuePromptsToEditor() {
  if (base_.queued_prompts.empty()) {
    SetTransientStatus("no queued prompts to restore");
    Render();
    return;
  }
  std::string combined;
  for (const auto& qp : base_.queued_prompts) {
    if (qp.synthetic) continue;
    if (!combined.empty()) combined += "\n\n";
    combined += qp.text;
  }
  if (combined.empty()) {
    SetTransientStatus("no user queued prompts to restore");
    Render();
    return;
  }
  if (!editor_.empty()) combined += "\n\n" + editor_.ExpandedText();
  if (!SubmitCmd(pike::session::ClearQueuedPrompts{})) {
    Render();
    return;
  }
  editor_.SetText(std::move(combined), kEditorEnd);
  SetTransientStatus("restored queued prompts to editor");
  Render();
}

void TuiController::SetThinkingLevel(pike::ai::ThinkingLevel level) {
  ReportActionStatus(
      channel_.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = level}}),
      "thinking=" + std::string{pike::ai::ThinkingLevelName(level)});
  Render();
}

void TuiController::CycleThinkingLevel() {
  auto cycled = channel_.CycleThinkingLevel();
  if (!cycled)
    SetPersistentStatus(ResultMessage(cycled.error()));
  else if (!*cycled)
    SetTransientStatus("model does not support thinking levels");
  else
    SetTransientStatus("thinking=" +
                       std::string{pike::ai::ThinkingLevelName(**cycled)});
  Render();
}

void TuiController::CycleModel(int delta) {
  auto cycled = channel_.CycleModel(/*backward=*/delta < 0);
  if (!cycled) {
    SetPersistentStatus(ResultMessage(cycled.error()));
    Render();
    return;
  }
  if (!*cycled) {
    SetTransientStatus(channel_.Models().Catalog().ScopedModels().empty()
                           ? "only one model available"
                           : "only one model in scope");
    Render();
    return;
  }
  const auto& res = **cycled;
  std::string msg = "model=" + res.model.id;
  if (res.model.SupportsReasoning() &&
      res.thinking_level != pike::ai::ThinkingLevel::kOff) {
    msg += " (thinking=" +
           std::string{pike::ai::ThinkingLevelName(res.thinking_level)} + ")";
  }
  SetTransientStatus(std::move(msg));
  overlays_.Close();
  Render();
}

void TuiController::ApplyModelThinkingOverrideAfterSwitch(
    std::string_view chosen_provider, const std::string& model_id,
    const std::optional<pike::ai::ModelInfo>& chosen_info) {
  if (chosen_provider.empty()) return;
  const auto& ovs = EffectiveSettings().tui.model_thinking_levels;
  const auto it = ovs.find(MakeFullModelId(chosen_provider, model_id));
  if (it == ovs.end()) return;
  const auto parsed = pike::ai::ParseThinkingLevel(it->second);
  if (!parsed) return;
  const auto eff = chosen_info ? chosen_info->ClampThinking(*parsed) : *parsed;
  if (channel_.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = eff}})) {
    SetTransientStatus(status_message_ + " (thinking=" +
                       std::string{pike::ai::ThinkingLevelName(eff)} + ")");
  }
}

void TuiController::SelectModel(const std::string& model) {
  if (SubmitCmd(pike::session::SwitchModel{.model = model})) {
    SetTransientStatus("model=" + model);
    auto info = CurrentModelInfo();
    std::string prov = (info && info->id == model) ? info->provider : "";
    if (prov.empty()) {
      for (const auto& m : AvailableChatModels()) {
        if (m.id == model) {
          info = m;
          prov = m.provider;
          break;
        }
      }
    }
    ApplyModelThinkingOverrideAfterSwitch(prov, model, info);
  }
  overlays_.Close();
  Render();
}

void TuiController::SelectDefaultModel(const std::string& provider,
                                       const std::string& model_id) {
  if (!SubmitCmd(pike::session::SwitchModel{.model = model_id})) {
    overlays_.Close();
    Render();
    return;
  }
  const std::string prov =
      provider.empty() ? std::string{CurrentProviderName()} : provider;
  auto info = CurrentModelInfo();
  if (!info || info->id != model_id) {
    for (const auto& m : AvailableChatModels()) {
      if (m.id == model_id && (prov.empty() || m.provider == prov)) {
        info = m;
        break;
      }
    }
  }
  SetTransientStatus("model=" + model_id + " (saved as default)");
  ApplyModelThinkingOverrideAfterSwitch(prov, model_id, info);
  Patch patch;
  patch.default_provider = prov;
  patch.default_model = model_id;
  (void)PersistSettings(std::move(patch), [&]() {
    local_settings_.tui.default_provider = prov;
    local_settings_.default_model = model_id;
  });
  overlays_.Close();
  Render();
}

void TuiController::SaveDefaultThinking(pike::ai::ThinkingLevel level) {
  if (!SubmitCmd(pike::session::SetThinkingLevel{.level = level})) {
    Render();
    return;
  }
  const std::string name{pike::ai::ThinkingLevelName(level)};
  auto [prov, id] = CurrentProviderAndModel();
  if (id.empty()) id = base_.model;
  const std::string key = MakeFullModelId(prov, id);
  const bool has_ov =
      !key.empty() &&
      EffectiveSettings().tui.model_thinking_levels.contains(key);
  SetTransientStatus("thinking=" + name + " (saved as default)");
  Patch patch;
  if (has_ov)
    patch.model_thinking_levels.emplace(key, name);
  else
    patch.default_thinking = name;
  (void)PersistSettings(std::move(patch), [&]() {
    if (has_ov)
      local_settings_.tui.model_thinking_levels[key] = name;
    else
      local_settings_.default_thinking = name;
  });
  Render();
}

void TuiController::ApplyScopedModels(
    const std::optional<std::vector<std::string>>& enabled_ids, bool persist) {
  const auto avail = BuildAvailableModelsList();
  std::vector<pike::ai::ScopedModel> scoped;
  user_cleared_scoped_models_ = enabled_ids && enabled_ids->empty();
  if (enabled_ids) {
    for (const auto& pat : *enabled_ids) {
      for (const auto& m : avail) {
        if (MakeFullModelId(m.provider, m.id) == pat || m.id == pat) {
          scoped.push_back({.model = m});
          break;
        }
      }
    }
  }
  channel_.Models().Catalog().SetScopedModels(std::move(scoped));
  RefreshStartupHeader();
  if (persist) {
    Patch patch;
    if (!enabled_ids) {
      patch.clear_enabled_models = true;
      SetTransientStatus("saved scoped models: all enabled");
    } else {
      patch.enabled_models = *enabled_ids;
      SetTransientStatus("saved " + std::to_string(enabled_ids->size()) +
                         " scoped model(s)");
    }
    (void)PersistSettings(std::move(patch), [&]() {
      local_settings_.enabled_models =
          enabled_ids.value_or(std::vector<std::string>{});
    });
  } else {
    SetTransientStatus(enabled_ids ? (std::to_string(enabled_ids->size()) +
                                      " scoped model(s) active")
                                   : "all models enabled");
  }
  Render();
}

void TuiController::PreviewTheme(const std::string& theme_selector) {
  ApplyResolvedTheme(theme_selector, /*full_redraw=*/true);
  Render();
}

void TuiController::ApplyTheme(const std::string& theme_selector) {
  Patch patch;
  patch.theme = theme_selector;
  if (!PersistSettings(std::move(patch),
                       [&]() { local_settings_.tui.theme = theme_selector; })) {
    Render();
    return;
  }
  cli_use_theme_.clear();
  active_theme_selector_ = theme_selector;
  ApplyResolvedTheme(active_theme_selector_, /*full_redraw=*/true);
  SetTransientStatus("theme=" + active_theme_selector_);
  RefreshSettingsOverlayIfOpen();
  Render();
}

void TuiController::SetModelThinkingLevel(
    const std::string& provider, const std::string& model_id,
    const std::optional<pike::ai::ThinkingLevel>& level) {
  const std::string key = MakeFullModelId(provider, model_id);
  Patch patch;
  patch.model_thinking_levels.emplace(
      key, level ? std::optional<std::string>{std::string{
                       pike::ai::ThinkingLevelName(*level)}}
                 : std::nullopt);
  if (!PersistSettings(std::move(patch), [&]() {
        if (level) {
          local_settings_.tui.model_thinking_levels[key] =
              std::string{pike::ai::ThinkingLevelName(*level)};
        } else {
          local_settings_.tui.model_thinking_levels.erase(key);
        }
      })) {
    Render();
    return;
  }
  if (level) {
    SetTransientStatus(
        key + " thinking=" + std::string{pike::ai::ThinkingLevelName(*level)});
    const auto [cp, cid] = CurrentProviderAndModel();
    if (cid == model_id && (provider.empty() || cp.empty() || cp == provider)) {
      (void)channel_.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = *level}});
    }
  } else {
    SetTransientStatus("cleared thinking override for " + key);
  }
  RefreshSettingsOverlayIfOpen();
  Render();
}

void TuiController::SelectModelByPattern(const std::string& pattern) {
  if (const auto avail = AvailableChatModels(); !avail.empty()) {
    const auto res = pike::ai::ResolveCliModel(pattern, avail, std::nullopt);
    if (!res.error.empty()) {
      SetPersistentStatus(res.error);
      Render();
      return;
    }
    if (res.model) {
      SelectModel(res.model->id);
      if (res.thinking_level) SetThinkingLevel(*res.thinking_level);
      return;
    }
  }
  SelectModel(pattern);
}

// ---- Completion, Prompt Submission & Declarative Slash Commands -----------

void TuiController::RefreshCompletion(bool allow_exact) {
  if (overlays_.IsModalOpen()) return;
  const auto req = DetectCompletion(editor_.text(), editor_.cursor());
  if (!req) {
    overlays_.CloseCompletion();
    return;
  }
  std::vector<CompletionItem> items;
  if (req->kind == CompletionRequest::Kind::kSlashCommand) {
    const auto rcs = pike::session::ListResourceCommands(base_);
    std::vector<ExtraSlashCommand> extras;
    extras.reserve(rcs.size());
    for (const auto& rc : rcs) {
      extras.push_back({rc.name, rc.description});
    }
    items = CompleteSlashCommands(req->token, extras);
  } else {
    items = CompleteFilePaths(req->token, std::string{channel_.WorkspaceRoot()},
                              completion_limits_);
  }
  if (items.empty()) {
    overlays_.CloseCompletion();
    return;
  }
  const bool exact_slash =
      req->kind == CompletionRequest::Kind::kSlashCommand &&
      items.front().insert == req->token &&
      std::none_of(items.begin() + 1, items.end(), [&](const auto& it) {
        return it.insert.starts_with(req->token);
      });
  if (!allow_exact &&
      (exact_slash ||
       std::none_of(items.begin(), items.end(),
                    [&](const auto& it) { return it.insert != req->token; }))) {
    overlays_.CloseCompletion();
    return;
  }
  overlays_.OpenCompletion(*req, std::move(items));
}

void TuiController::AdmitFollowUp() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
}
void TuiController::SubmitEditor() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
}

bool TuiController::IsPromptTemplateOrSkillInvocation(
    std::string_view line) const {
  if (!line.starts_with('/')) return false;
  const auto sp = line.find_first_of(" \t\r\n");
  const auto name =
      (sp == std::string_view::npos ? line : line.substr(0, sp)).substr(1);
  for (const auto& rc : pike::session::ListResourceCommands(base_)) {
    if (rc.name == name) return true;
  }
  return false;
}

void TuiController::SubmitPromptLine(const std::string& line,
                                     pike::session::PromptDelivery delivery) {
  const bool queued = base_.status == pike::session::SessionStatus::kRunning;
  auto images = std::move(pending_images_);
  auto image_meta = std::move(pending_image_meta_);
  ClearEditor();
  if (queued) {
    SetTransientStatus(delivery == pike::session::PromptDelivery::kFollowUp
                           ? "follow-up queued"
                           : "steering queued");
  } else {
    ClearStatus();
  }
  const auto runs_before = base_.prompt_runs;
  pike::session::SessionCommand cmd{pike::session::SubmitPrompt{
      .prompt = line, .images = std::move(images), .delivery = delivery}};
  if (auto sub = channel_.Submit(cmd); !sub) {
    editor_.SetText(line, kEditorEnd);
    const bool aborted =
        base_.prompt_runs == runs_before + 1 &&
        base_.last_outcome == pike::session::RunOutcome::kAborted;
    if (!aborted) {
      pending_images_ =
          std::move(std::get<pike::session::SubmitPrompt>(cmd).images);
      pending_image_meta_ = std::move(image_meta);
      SetPersistentStatus(ResultMessage(sub.error()));
    }
    RefreshCompletion(/*allow_exact=*/false);
    Render();
    return;
  }
  if (!line.empty()) history_.Add(line);
  ResetHistoryCursor(history_cursor_, history_);
  Render();
}

void TuiController::SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
  const std::string line = TrimAscii(editor_.ExpandedText());
  if (line.empty() && pending_images_.empty()) return;
  if (!line.empty() && line.front() == '/') return HandleSlash(line, delivery);
  if (!line.empty() && line.front() == '!') {
    const bool excl = line.size() >= 2 && line[1] == '!';
    return HandleShell(line.substr(excl ? 2 : 1), excl);
  }
  SubmitPromptLine(line, delivery);
}

void TuiController::HandleThinkingSlash(const std::string& a) {
  if (a.empty()) return OpenThinkingSelector();
  if (const auto p = pike::ai::ParseThinkingLevel(a)) {
    return SetThinkingLevel(*p);
  }
  SetTransientStatus(
      "usage: /thinking [off|minimal|low|medium|high|xhigh|max]");
  Render();
}

void TuiController::HandleNameSlash(const std::string& a) {
  if (a.empty()) {
    SetTransientStatus(base_.session_name.empty()
                           ? "session has no name (use /name <name>)"
                           : "session name: " + base_.session_name);
  } else {
    ReportActionStatus(channel_.Submit(pike::session::SessionCommand{
                           pike::session::SetSessionName{.name = a}}),
                       "session named: " + a);
  }
  Render();
}

void TuiController::HandleTrustSlash(const std::string& a) {
  if (a.empty()) return OpenTrustSelector();
  const auto act = ParseProjectTrustAction(a);
  if (!act) {
    SetTransientStatus(
        "usage: /trust [approve|parent|session|deny|deny_session|clear]");
    Render();
    return;
  }
  SubmitCmdAndRender(pike::session::SetProjectTrust{.action = *act});
}

void TuiController::HandleSlash(const std::string& line,
                                pike::session::PromptDelivery delivery) {
  const auto sp = line.find_first_of(" \t\r\n");
  const std::string cmd = sp == std::string::npos ? line : line.substr(0, sp);
  const std::string arg =
      sp == std::string::npos ? "" : TrimAscii(line.substr(sp + 1));

  if (const auto* spec = FindBuiltinSlashCommand(cmd)) {
    if (!spec->allow_while_running &&
        base_.status == pike::session::SessionStatus::kRunning) {
      SetTransientStatus("a run is active; Esc/Ctrl+C interrupts");
      Render();
      return;
    }
    struct Entry {
      std::string_view name;
      void (*run)(TuiController&, const std::string&);
    };
    static constexpr std::array<Entry, 25> kHandlers = {{
        {"/quit",
         [](TuiController& c, const std::string&) { c.RequestExit(0); }},
        {"/help",
         [](TuiController& c, const std::string&) {
           c.SetTransientStatus(FormatSlashHelpLine());
           c.Render();
         }},
        {"/hotkeys",
         [](TuiController& c, const std::string&) { c.OpenHotkeysOverlay(); }},
        {"/copy", [](TuiController& c,
                     const std::string&) { c.CopyLastAssistantMessage(); }},
        {"/settings",
         [](TuiController& c, const std::string&) { c.OpenSettingsOverlay(); }},
        {"/scoped-models",
         [](TuiController& c, const std::string&) {
           c.OpenScopedModelsOverlay();
         }},
        {"/thinking", [](TuiController& c,
                         const std::string& a) { c.HandleThinkingSlash(a); }},
        {"/name",
         [](TuiController& c, const std::string& a) { c.HandleNameSlash(a); }},
        {"/session",
         [](TuiController& c, const std::string&) { c.ShowSessionStats(); }},
        {"/jobs",
         [](TuiController& c, const std::string& a) {
           c.SetTransientStatus(ExecuteJobsSlash(c.base_, c.channel_, a));
           c.Render();
         }},
        {"/model",
         [](TuiController& c, const std::string& a) {
           a.empty() ? c.OpenModelSelector() : c.SelectModelByPattern(a);
         }},
        {"/new",
         [](TuiController& c, const std::string&) { c.StartNewSession(); }},
        {"/resume",
         [](TuiController& c, const std::string& a) {
           a.empty() ? c.OpenSessionSelector(false) : c.SwitchSession(a);
         }},
        {"/tree",
         [](TuiController& c, const std::string& a) {
           if (a.empty()) return c.OpenTreeSelector();
           c.SubmitCmdAndRender(
               pike::session::SwitchBranch{.record_id = a == "root" ? "" : a});
         }},
        {"/fork",
         [](TuiController& c, const std::string& a) {
           a.empty() ? c.OpenForkSelector() : c.ForkSession(a);
         }},
        {"/clone",
         [](TuiController& c, const std::string&) {
           if (!c.SubmitCmd(pike::session::CloneSession{})) c.Render();
         }},
        {"/import",
         [](TuiController& c, const std::string& a) {
           if (a.empty()) {
             c.SetTransientStatus("usage: /import <path.jsonl>");
             c.Render();
           } else if (!c.SubmitCmd(
                          pike::session::ImportSession{.input_path = a})) {
             c.Render();
           }
         }},
        {"/export",
         [](TuiController& c, const std::string& a) {
           c.SubmitCmdAndRender(pike::session::ExportSession{.output_path = a});
         }},
        {"/compact",
         [](TuiController& c, const std::string& a) {
           c.ReportActionStatus(
               c.channel_.Submit(pike::session::SessionCommand{
                   pike::session::CompactSession{.instructions = a}}),
               "compaction boundary recorded");
           c.Render();
         }},
        {"/reload",
         [](TuiController& c, const std::string&) {
           c.pending_model_refresh_after_reload_ = true;
           if (!c.SubmitCmd(pike::session::ReloadResources{})) {
             c.pending_model_refresh_after_reload_ = false;
           }
           c.Render();
         }},
        {"/trust",
         [](TuiController& c, const std::string& a) { c.HandleTrustSlash(a); }},
        {"/mcp",
         [](TuiController& c, const std::string& a) {
           a.empty() ? c.OpenMcpOverlay() : c.HandleMcpSubcommand(a);
         }},
        {"/provider",
         [](TuiController& c, const std::string&) { c.OpenProviderOverlay(); }},
        {"/login", [](TuiController& c,
                      const std::string& a) { c.OpenProviderOverlay(a); }},
        {"/logout",
         [](TuiController& c, const std::string& a) {
           a.empty() ? c.OpenProviderOverlay() : c.ProviderLogout(a);
         }},
    }};
    for (const auto& h : kHandlers) {
      if (h.name == cmd) {
        if (cmd != "/quit") ClearEditor();
        h.run(*this, arg);
        return;
      }
    }
  }
  if (IsPromptTemplateOrSkillInvocation(line)) {
    return SubmitPromptLine(line, delivery);
  }
  SetTransientStatus("unknown command " + cmd);
  ClearEditor();
  Render();
}

void TuiController::ShowSessionStats() {
  const auto u = pike::session::ComputeSessionStats(base_, CurrentModelInfo());
  std::string cost = "—";
  if (u.has_known_cost) {
    std::array<char, 32> b{};
    std::snprintf(b.data(), b.size(), "$%.4f", u.total_cost_usd);
    cost = b.data();
  }
  std::string body =
      "ID: " + base_.session_id +
      (base_.session_name.empty() ? "" : "  (" + base_.session_name + ")") +
      "\nLocator: " +
      (base_.session_locator.empty() ? "(in-memory)" : base_.session_locator) +
      "\nModel: " +
      (base_.model.empty() ? std::string{CurrentActiveModel()} : base_.model) +
      "  Thinking: " + base_.thinking_level +
      "\nMessages: user=" + std::to_string(u.user_messages) +
      " assistant=" + std::to_string(u.assistant_messages) +
      " tools=" + std::to_string(u.tool_results) +
      " bash=" + std::to_string(u.bash_commands) +
      " total_records=" + std::to_string(base_.records.size()) +
      "\nTokens: in=" + std::to_string(u.input_tokens) +
      " out=" + std::to_string(u.output_tokens) +
      " cacheRead=" + std::to_string(u.cache_read_tokens) +
      " cacheWrite=" + std::to_string(u.cache_write_tokens) +
      " total=" + std::to_string(u.total_tokens) + "  Cost: " + cost;
  if (u.context_window > 0) {
    if (u.context_tokens) {
      const int pct = static_cast<int>(std::min<std::int64_t>(
          100, (*u.context_tokens * 100) / u.context_window));
      body += "\nContext: " + FormatCompactCount(*u.context_tokens) + " / " +
              FormatCompactCount(u.context_window) + " (" +
              std::to_string(pct) + "%)";
    } else {
      body += "\nContext: ? / " + FormatCompactCount(u.context_window);
    }
  } else if (u.context_tokens) {
    body += "\nContext: " + FormatCompactCount(*u.context_tokens) +
            " (window unknown)";
  }
  transcript_.AddNotice({.kind = TranscriptNotice::Kind::kInfo,
                         .title = "Session statistics",
                         .body = std::move(body)});
  SetTransientStatus("session " + base_.session_id +
                     "  records=" + std::to_string(base_.records.size()));
  Render();
}

void TuiController::HandleMcpSubcommand(const std::string& argument) {
  pike::session::ManageMcp cmd;
  if (argument == "status") {
    cmd.action = pike::session::McpAction::kStatus;
  } else {
    const auto sp1 = argument.find_first_of(" \t");
    const std::string sub =
        sp1 == std::string::npos ? argument : argument.substr(0, sp1);
    const std::string rest =
        sp1 == std::string::npos ? "" : TrimAscii(argument.substr(sp1 + 1));
    if (sub == "reconnect") {
      cmd.action = pike::session::McpAction::kReconnect;
      cmd.server = rest;
    } else if ((sub == "enable" || sub == "disable" || sub == "logout") &&
               !rest.empty()) {
      cmd.action = sub == "enable"    ? pike::session::McpAction::kEnable
                   : sub == "disable" ? pike::session::McpAction::kDisable
                                      : pike::session::McpAction::kLogout;
      cmd.server = rest;
    } else if (sub == "exposure") {
      const auto sp2 = rest.find_first_of(" \t");
      if (sp2 == std::string::npos) {
        SetTransientStatus(
            "usage: /mcp exposure <server> <deferred|direct|hidden>");
        Render();
        return;
      }
      cmd.action = pike::session::McpAction::kSetExposure;
      cmd.server = rest.substr(0, sp2);
      cmd.exposure = TrimAscii(rest.substr(sp2 + 1));
    } else {
      SetTransientStatus(
          "usage: /mcp [status|reconnect [srv]|enable <srv>|disable <srv>|"
          "exposure <srv> <mode>|logout <srv>]");
      Render();
      return;
    }
  }
  SubmitCmdAndRender(std::move(cmd));
}

void TuiController::HandleShell(std::string command,
                                bool exclude_from_context) {
  command = TrimAscii(command);
  if (command.empty()) {
    SetTransientStatus("usage: !<shell command> or !!<shell command>");
    Render();
    return;
  }
  if (base_.status != pike::session::SessionStatus::kIdle) {
    SetTransientStatus("a run is active; Esc/Ctrl+C interrupts");
    Render();
    return;
  }
  ClearEditor();
  SetTransientStatus("running shell command");
  const std::string copy = command;
  if (SubmitCmd(pike::session::RunUserBash{
          .command = std::move(command),
          .exclude_from_context = exclude_from_context})) {
    OnUserBashStarted(copy, exclude_from_context);
  }
  Render();
}

void TuiController::InterruptRun() {
  ClearTransientStatus();
  SubmitCmdAndRender(pike::session::InterruptRun{});
  if (base_.status == pike::session::SessionStatus::kRunning &&
      interrupt_retries_ < 50) {
    ++interrupt_retries_;
    const auto weak = lifetime_.Weak();
    interrupt_retry_timer_.ScheduleAfter(
        pike::EventLoop::Milliseconds{10}, [weak]() {
          if (auto* self = weak.Get();
              self && !self->exit_requested_ &&
              self->base_.status == pike::session::SessionStatus::kRunning) {
            self->InterruptRun();
          }
        });
  }
}

void TuiController::SwitchSession(const std::string& session_path_or_id) {
  if (!SubmitCmd(pike::session::ResumeSession{.session_path_or_id =
                                                  session_path_or_id})) {
    Render();
  }
}

void TuiController::StartNewSession() {
  if (!SubmitCmd(pike::session::NewSession{})) Render();
}

// ---- Overlay Openers & Settings Cycling -----------------------------------

std::string_view TuiController::CurrentActiveModel() const noexcept {
  return !base_.model.empty() ? base_.model : channel_.Snapshot().model;
}

std::string_view TuiController::CurrentProviderName() const noexcept {
  if (!base_.provider.empty()) return base_.provider;
  if (!channel_.Snapshot().provider.empty())
    return channel_.Snapshot().provider;
  return channel_.Models().Inference().IsMock() ? "mock" : "";
}

std::optional<pike::ai::ModelInfo> TuiController::CurrentModelInfo() const {
  const auto active = CurrentActiveModel();
  return active.empty() ? std::nullopt
                        : channel_.Models().Catalog().ResolveModel(active);
}

std::vector<pike::ai::ModelInfo> TuiController::AvailableChatModels() const {
  std::vector<pike::ai::ModelInfo> out;
  for (auto& m : channel_.Models().Catalog().AvailableModels()) {
    if (m.kind == pike::ai::ModelKind::kChat) out.push_back(std::move(m));
  }
  return out;
}

std::vector<pike::ai::ModelInfo> TuiController::BuildAvailableModelsList()
    const {
  auto out = AvailableChatModels();
  if (out.empty() &&
      (channel_.Models().Inference().IsMock() || base_.provider == "mock")) {
    out.push_back({.id = "mock", .name = "Mock Model", .provider = "mock"});
  }
  return out;
}

std::vector<pike::ai::ModelInfo> TuiController::ScopedModelInfos() const {
  std::vector<pike::ai::ModelInfo> out;
  for (const auto& sm : channel_.Models().Catalog().ScopedModels()) {
    out.push_back(sm.model);
  }
  return out;
}

void TuiController::RefreshModelsAsync() {
  const auto gen = active_model_refresh_op_.Begin();
  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Catalog().Refresh(
      {.force_refresh = true, .save_cache = true},
      active_model_refresh_op_.cancel.Token());
  active_model_refresh_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen,
           in_sync](pike::Result<pike::ai::CatalogRefreshReport> res) {
            auto* self = weak.Get();
            if (!self || !self->active_model_refresh_op_.IsCurrent(gen)) return;
            self->active_model_refresh_op_.Clear(gen);
            if (!res) {
              self->SetPersistentStatus("model refresh failed: " +
                                        res.error().message);
            }
            if (*in_sync) return;
            auto avail = self->BuildAvailableModelsList();
            if (self->overlays_.IsActive<ModelOverlay>()) {
              self->overlays_.RefreshModel(
                  std::move(avail), self->ScopedModelInfos(), "",
                  res.has_value(),
                  res ? ""
                      : ("Could not refresh model catalogs: " +
                         res.error().message));
              self->Render();
            } else if (self->overlays_.IsActive<ScopedModelsOverlay>()) {
              self->overlays_.RefreshScopedModels(
                  std::move(avail),
                  res ? "" : "Model refresh failed; showing cached models.",
                  res ? ThemeToken::kSuccess : ThemeToken::kWarning);
              self->Render();
            }
          }));
  *in_sync = false;
}

void TuiController::OpenModelSelector() {
  const auto& eff = EffectiveSettings();
  auto [prov, mid] = CurrentProviderAndModel();
  overlays_.OpenModel(
      {.all_models = BuildAvailableModelsList(),
       .scoped_models = ScopedModelInfos(),
       .current_provider = std::move(prov),
       .current_model_id = std::move(mid),
       .default_provider = eff.tui.default_provider.value_or(""),
       .default_model_id = eff.default_model.value_or("")});
  Render();
  RefreshModelsAsync();
}

void TuiController::OpenThinkingSelector() {
  const auto& eff = EffectiveSettings();
  auto [prov, id] = CurrentProviderAndModel();
  const auto it = eff.tui.model_thinking_levels.find(MakeFullModelId(prov, id));
  overlays_.OpenThinking(
      {.levels = channel_.Models().Catalog().AvailableThinkingLevels(
           CurrentActiveModel()),
       .current_level = base_.thinking_level,
       .default_level = it != eff.tui.model_thinking_levels.end()
                            ? std::optional<std::string>{it->second}
                            : eff.default_thinking});
  Render();
}

void TuiController::OpenScopedModelsOverlay() {
  ScopedModelsOverlay st{.all_models = BuildAvailableModelsList()};
  std::unordered_map<std::string, std::string> by_short;
  for (const auto& m : st.all_models) {
    by_short.try_emplace(m.id, MakeFullModelId(m.provider, m.id));
  }
  const auto& cfg_en = EffectiveSettings().enabled_models;
  const auto rt_scoped = channel_.Models().Catalog().ScopedModels();
  if (!rt_scoped.empty()) {
    std::vector<std::string> ids;
    for (const auto& sm : rt_scoped) {
      ids.push_back(MakeFullModelId(sm.model.provider, sm.model.id));
    }
    st.enabled_ids = std::move(ids);
  } else if (!cfg_en.empty()) {
    std::vector<std::string> ids;
    for (const auto& pat : cfg_en) {
      if (pat.find('/') == std::string::npos) {
        if (const auto it = by_short.find(pat); it != by_short.end()) {
          ids.push_back(it->second);
          continue;
        }
      }
      ids.push_back(pat);
    }
    st.enabled_ids = std::move(ids);
  } else if (user_cleared_scoped_models_) {
    st.enabled_ids = std::vector<std::string>{};
  }
  overlays_.OpenScopedModels(std::move(st));
  Render();
  RefreshModelsAsync();
}

std::vector<SettingsItemSpec> TuiController::BuildSettingsItems() const {
  const SettingReadCtx ctx{
      EffectiveSettings(),    base_,         renderer_, caps_, overlays_,
      active_theme_selector_, hide_thinking_};
  std::vector<SettingsItemSpec> out;
  out.reserve(SettingDescriptors().size());
  for (const auto& d : SettingDescriptors()) {
    out.push_back({std::string{d.key}, std::string{d.label}, d.get_value(ctx),
                   std::string{d.description}});
  }
  return out;
}

SettingsOverlay TuiController::BuildSettingsOverlayState() const {
  const auto& s = EffectiveSettings();
  auto [prov, mid] = CurrentProviderAndModel();
  return {.items = BuildSettingsItems(),
          .available_themes = CollectThemeNames(base_.resources.themes),
          .available_models = BuildAvailableModelsList(),
          .current_provider = std::move(prov),
          .current_model_id = std::move(mid),
          .default_provider = s.tui.default_provider.value_or(""),
          .default_model_id = s.default_model.value_or(""),
          .global_default_thinking = s.default_thinking.value_or("off"),
          .model_thinking_levels = s.tui.model_thinking_levels,
          .terminal_appearance = CurrentTerminalAppearance()};
}

void TuiController::RefreshSettingsOverlayIfOpen() {
  if (!overlays_.IsActive<SettingsOverlay>()) return;
  const auto& eff = EffectiveSettings();
  overlays_.RefreshSettings(BuildSettingsItems(), eff.tui.model_thinking_levels,
                            eff.default_thinking.value_or("off"));
}

void TuiController::OpenSettingsOverlay() {
  overlays_.OpenSettings(BuildSettingsOverlayState());
  Render();
}

void TuiController::CycleSettingItem(const std::string& key) {
  SettingCycleOutcome out;
  bool matched = false;
  if (key == "default_thinking") {
    CycleThinkingLevel();
    out.patch.default_thinking = base_.thinking_level;
    out.status = status_message_;
    out.apply_local = [this]() {
      local_settings_.default_thinking = base_.thinking_level;
    };
    matched = true;
  } else {
    SettingMutCtx ctx{EffectiveSettings(), local_settings_, base_,
                      renderer_,           channel_,        caps_,
                      overlays_,           hide_thinking_};
    for (const auto& d : SettingDescriptors()) {
      if (d.key == key && d.cycle != nullptr) {
        d.cycle(ctx, out);
        out.status = key + "=" + out.status;
        matched = true;
        break;
      }
    }
  }
  if (!matched) return;

  if (!PersistSettings(out.patch, [&]() {
        if (out.apply_local) out.apply_local();
        if (out.patch.show_terminal_progress) SyncTerminalProgress();
      })) {
    Render();
    return;
  }
  if (out.new_tui_mode) renderer_.SetMode(*out.new_tui_mode);
  if (out.new_hide_thinking) hide_thinking_ = *out.new_hide_thinking;
  if (out.new_hw_cursor || out.new_clear_on_shrink) {
    if (out.new_hw_cursor) caps_.hardware_cursor = *out.new_hw_cursor;
    if (out.new_clear_on_shrink)
      caps_.clear_on_shrink = *out.new_clear_on_shrink;
    renderer_.SetCapabilities(caps_);
  }
  if (out.new_autocomplete_max) {
    overlays_.SetAutocompleteMaxVisible(*out.new_autocomplete_max);
  }
  if (out.patch.show_terminal_progress) UpdateProgramStatus();
  if (out.refresh_header) RefreshStartupHeader();
  if (out.redraw_transcript) {
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
  }
  SetTransientStatus(std::move(out.status));
  RefreshSettingsOverlayIfOpen();
  Render();
}

void TuiController::OpenSessionSelector(bool all_dirs, bool preserve_view) {
  std::vector<pike::session::SessionSummary> list;
  auto res = all_dirs ? pike::session::ListAllPersistedSessions(
                            std::string{channel_.SessionDir()})
                      : pike::session::ListPersistedSessions(
                            std::string{channel_.SessionDir()},
                            std::string{channel_.WorkspaceRoot()});
  if (!res)
    SetPersistentStatus(ResultMessage(res.error()));
  else
    list = std::move(*res);
  if (preserve_view && overlays_.IsActive<SessionOverlay>()) {
    overlays_.RefreshSession(std::move(list), all_dirs);
  } else {
    overlays_.OpenSession(std::move(list), all_dirs, base_.session_locator,
                          base_.session_id);
  }
  Render();
}

void TuiController::OpenTreeSelector(std::string_view initial_selected_id) {
  overlays_.OpenTree(
      BuildTreeNodes(base_), base_.active_cursor,
      ParseTreeFilterMode(EffectiveSettings().tui.tree_filter_mode),
      initial_selected_id);
  Render();
}

void TuiController::OpenForkSelector() {
  std::vector<SelectorItem> items;
  for (const auto& msg : pike::session::ListForkableUserMessages(base_)) {
    items.push_back({ShortSessionId(msg.entry_id) + "  " +
                         TruncateToWidth(OneLine(msg.text), 60),
                     msg.entry_id, ""});
  }
  if (items.empty()) {
    overlays_.Close();
    SetTransientStatus("no user messages to fork");
  } else {
    overlays_.OpenSimpleSelector(SimpleSelectorOverlay::Kind::kFork,
                                 std::move(items));
  }
  Render();
}

void TuiController::OpenTrustSelector() {
  overlays_.OpenSimpleSelector(
      SimpleSelectorOverlay::Kind::kTrust,
      {{"Trust (save to trust.json)", "trust", ""},
       {"Trust parent folder (save to trust.json)", "parent", ""},
       {"Trust (this session only)", "session", ""},
       {"Do not trust (save to trust.json)", "untrust", ""},
       {"Do not trust (this session only)", "deny_session", ""},
       {"Clear saved decision", "clear", ""}});
  Render();
}

void TuiController::OpenMcpOverlay() {
  overlays_.OpenMcp(base_.mcp_servers);
  Render();
}

void TuiController::OpenHotkeysOverlay() {
  overlays_.OpenHotkeys(keybindings_.FormatHotkeysLines());
  Render();
}

// ---- Provider Management & Hot-Reload -------------------------------------

std::vector<ProviderOverlayEntry> TuiController::BuildProviderOverlayEntries()
    const {
  std::vector<ProviderOverlayEntry> ready, inactive;
  for (auto& st : channel_.Models().Catalog().ProviderStatuses()) {
    ProviderOverlayEntry e{.has_stored_key = st.has_stored_key};
    if (const auto it = provider_unreachable_reasons_.find(st.name);
        it != provider_unreachable_reasons_.end()) {
      e.unreachable = true;
      e.probe_note = it->second;
    } else if (const auto nit = provider_probe_notes_.find(st.name);
               nit != provider_probe_notes_.end()) {
      e.probe_note = nit->second;
    }
    e.status = std::move(st);
    (e.status.ready ? ready : inactive).push_back(std::move(e));
  }
  auto by_name = [](const auto& a, const auto& b) {
    return a.status.name < b.status.name;
  };
  std::sort(ready.begin(), ready.end(), by_name);
  std::sort(inactive.begin(), inactive.end(), by_name);
  ready.insert(ready.end(), std::make_move_iterator(inactive.begin()),
               std::make_move_iterator(inactive.end()));
  ready.push_back({.is_add_custom = true});
  return ready;
}

void TuiController::OpenProviderOverlay(std::string initial_login_provider) {
  overlays_.OpenProvider(BuildProviderOverlayEntries(),
                         std::move(initial_login_provider));
  Render();
}

void TuiController::FinishProviderOverlayUpdate(std::string banner,
                                                ThemeToken status_color,
                                                bool return_to_list) {
  status_color == ThemeToken::kError ? SetPersistentStatus(banner)
                                     : SetTransientStatus(banner);
  RefreshStartupHeader();
  if (overlays_.IsActive<ProviderOverlay>()) {
    overlays_.RefreshProvider(BuildProviderOverlayEntries(), std::move(banner),
                              status_color, return_to_list);
  }
  Render();
}

void TuiController::RunProviderProbe(
    std::string probing_message, pike::ai::ProbeTarget target,
    std::function<void(TuiController&,
                       pike::Result<pike::ai::ProviderProbeResult>)>
        on_done) {
  const auto gen = active_provider_op_.Begin();
  overlays_.SetProviderProbing(std::move(probing_message));
  Render();
  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Providers().Probe(
      std::move(target), {.save_cache = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen,
      pike::StartTask(channel_.Loop(), std::move(task),
                      [weak, gen, on_done = std::move(on_done)](
                          pike::Result<pike::ai::ProviderProbeResult> res) {
                        auto* self = weak.Get();
                        if (!self || !self->active_provider_op_.IsCurrent(gen))
                          return;
                        self->active_provider_op_.Clear(gen);
                        on_done(*self, std::move(res));
                      }));
}

void TuiController::ProbeSavedProvider(const std::string& name,
                                       std::string probing_msg,
                                       std::string ok_prefix,
                                       std::string fail_prefix) {
  RunProviderProbe(
      std::move(probing_msg), pike::ai::SavedProviderTarget{.name = name},
      [name, ok_prefix = std::move(ok_prefix),
       fail_prefix = std::move(fail_prefix)](
          TuiController& self,
          pike::Result<pike::ai::ProviderProbeResult> res) {
        if (res && res->ok) {
          self.provider_unreachable_reasons_.erase(name);
          self.provider_probe_notes_[name] = FormatProbeSummary(*res);
          self.FinishProviderOverlayUpdate(ok_prefix + FormatProbeSummary(*res),
                                           ThemeToken::kSuccess);
        } else {
          const std::string err = ExtractProbeFailure(res);
          self.provider_unreachable_reasons_[name] = err;
          self.FinishProviderOverlayUpdate(fail_prefix + err,
                                           ThemeToken::kError);
        }
      });
}

void TuiController::OnCatalogUpdated() {
  if (!lifetime_.Alive() || exit_requested_) return;
  RefreshStartupHeader();
  if (!HasZeroReadyProviders()) ClearStatusIf(StatusKind::kNoReadyProviders);
  if (overlays_.IsActive<ModelOverlay>()) {
    overlays_.RefreshModel(BuildAvailableModelsList(), ScopedModelInfos(), "",
                           true, "");
  } else if (overlays_.IsActive<ScopedModelsOverlay>()) {
    overlays_.RefreshScopedModels(BuildAvailableModelsList(), "",
                                  ThemeToken::kSuccess);
  } else if (const auto* p = overlays_.ActiveAs<ProviderOverlay>();
             p != nullptr && p->mode == ProviderOverlayMode::kList) {
    overlays_.RefreshProvider(BuildProviderOverlayEntries(), {},
                              ThemeToken::kMuted, /*return_to_list=*/false);
  }
  Render();
}

void TuiController::ProviderLogin(const std::string& name,
                                  const std::string& api_key) {
  const auto weak = lifetime_.Weak();
  const auto saved = channel_.Models().Providers().Login(name, api_key);
  if (!weak.Alive()) return;
  if (!saved) {
    SetPersistentStatus(ResultMessage(saved.error()));
    overlays_.SetProviderError(saved.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  ProbeSavedProvider(name, "Saved key for " + name + "; probing /models...",
                     "Saved key for " + name + " · ",
                     "Saved key for " + name + ", but /models probe failed: ");
}

void TuiController::ProviderLogout(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Logout(name);
  if (!weak.Alive()) return;
  if (!removed) {
    SetPersistentStatus(ResultMessage(removed.error()));
    overlays_.SetProviderError(removed.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  FinishProviderOverlayUpdate(*removed
                                  ? ("Removed stored API key for " + name)
                                  : ("No stored API key found for " + name),
                              ThemeToken::kSuccess);
}

void TuiController::ProviderRemove(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Remove(name);
  if (!weak.Alive()) return;
  if (!removed) {
    SetPersistentStatus(ResultMessage(removed.error()));
    overlays_.SetProviderError(removed.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  FinishProviderOverlayUpdate(removed->is_preset
                                  ? ("Reset custom override for preset " + name)
                                  : ("Removed provider " + name),
                              ThemeToken::kSuccess);
}

void TuiController::ProviderTest(const std::string& name) {
  ProbeSavedProvider(name, "Testing " + name + " /models...",
                     "Tested " + name + " · ", name + " unreachable: ");
}

void TuiController::ProviderAdd(const ProviderAddDraft& draft) {
  auto make_add_req = [](const ProviderAddDraft& d) {
    return pike::ai::AddProviderRequest{
        .name = d.name,
        .base_url = d.base_url,
        .protocol = d.protocol,
        .auth_mode = d.auth_mode,
        .api_key = d.api_key,
        .api_key_env = d.api_key_env,
        .allow_insecure_http = d.allow_insecure_http,
    };
  };
  if (draft.auth_mode == pike::ai::ProviderAuthMode::kEnvVar) {
    const char* env_val = !draft.api_key_env.empty()
                              ? std::getenv(draft.api_key_env.c_str())
                              : nullptr;
    if (env_val == nullptr || env_val[0] == '\0') {
      const auto gen = active_provider_op_.Begin();
      const auto weak = lifetime_.Weak();
      const auto saved = channel_.Models().Providers().Add(make_add_req(draft));
      if (!weak.Alive()) return;
      active_provider_op_.Clear(gen);
      if (!saved) {
        SetPersistentStatus(ResultMessage(saved.error()));
        overlays_.SetProviderError(saved.error().message,
                                   ProviderOverlayMode::kList);
        Render();
        return;
      }
      provider_unreachable_reasons_.erase(draft.name);
      provider_probe_notes_.erase(draft.name);
      FinishProviderOverlayUpdate("Saved '" + draft.name + "'; export " +
                                      draft.api_key_env + " to activate",
                                  ThemeToken::kSuccess);
      return;
    }
  }
  const auto weak = lifetime_.Weak();
  RunProviderProbe(
      "Probing " + draft.name + " /models...",
      pike::ai::CandidateProviderTarget{
          .name = draft.name,
          .protocol = draft.protocol,
          .base_url = draft.base_url,
          .api_key_env = draft.auth_mode == pike::ai::ProviderAuthMode::kEnvVar
                             ? draft.api_key_env
                             : std::string{},
          .api_key = draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey
                         ? draft.api_key
                         : std::string{},
          .allow_insecure_http = draft.allow_insecure_http,
      },
      [weak, draft, make_add_req](
          TuiController& self,
          pike::Result<pike::ai::ProviderProbeResult> res) {
        if (!res || !res->ok) {
          const std::string err = ExtractProbeFailure(res);
          self.SetPersistentStatus("Probe failed for " + draft.name + ": " +
                                   err);
          self.overlays_.SetProviderError("Probe failed: " + err,
                                          ProviderOverlayMode::kAddUrl);
          self.Render();
          return;
        }
        const auto saved =
            self.channel_.Models().Providers().Add(make_add_req(draft));
        auto* alive = weak.Get();
        if (!alive) return;
        if (!saved) {
          alive->SetPersistentStatus(ResultMessage(saved.error()));
          alive->overlays_.SetProviderError(saved.error().message,
                                            ProviderOverlayMode::kList);
          alive->Render();
          return;
        }
        alive->provider_unreachable_reasons_.erase(draft.name);
        alive->provider_probe_notes_[draft.name] = FormatProbeSummary(*res);
        alive->FinishProviderOverlayUpdate(
            "Added " + draft.name + " · " + FormatProbeSummary(*res),
            ThemeToken::kSuccess);
      });
}

void TuiController::ProviderReload() {
  if (channel_.Models().Inference().IsMock()) {
    return FinishProviderOverlayUpdate("Reloaded providers and catalog",
                                       ThemeToken::kSuccess);
  }
  const auto gen = active_provider_op_.Begin();
  overlays_.SetProviderProbing("Reloading providers and catalog...");
  Render();
  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Providers().Reload(
      {.refresh_catalog = true, .force_refresh = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen, pike::StartTask(
               channel_.Loop(), std::move(task),
               [weak, gen](pike::Result<pike::ai::ReloadReport> res) {
                 auto* self = weak.Get();
                 if (!self || !self->active_provider_op_.IsCurrent(gen)) return;
                 self->active_provider_op_.Clear(gen);
                 if (!res) {
                   self->FinishProviderOverlayUpdate(
                       "Reload failed: " + res.error().message,
                       ThemeToken::kError);
                 } else {
                   self->FinishProviderOverlayUpdate(
                       "Reloaded providers and catalog", ThemeToken::kSuccess);
                 }
               }));
}

}  // namespace pike::tui::detail
