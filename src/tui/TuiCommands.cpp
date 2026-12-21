#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Task.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui::detail {

struct TuiCommandOps {
  using Settings = pike::config::Settings;
  using TuiSettings = pike::config::TuiSettings;
  using TerminalSettings = pike::config::TerminalSettings;
  using ImageSettings = pike::config::ImageSettings;
  using Patch = pike::config::UserSettingsPatch;

  struct Outcome {
    Patch patch{};
    std::string status{};
    std::function<void()> apply_local{};
    std::function<void()> apply_post{};
    bool redraw{false};
    bool header{false};
  };

  struct Descriptor {
    std::string_view key;
    std::string_view label;
    std::string_view description;
    std::string (*get)(const TuiController&);
    void (*cycle)(TuiController&, Outcome&);
  };

  template <typename T, std::size_t N>
  static T CycleIn(const T& current, const std::array<T, N>& values) {
    for (std::size_t i = 0; i < N; ++i) {
      if (current == values[i]) return values[(i + 1) % N];
    }
    return values[0];
  }

  static std::string BoolStr(bool v) { return v ? "true" : "false"; }

  template <typename M>
  struct MemberOwner;
  template <typename O, typename T>
  struct MemberOwner<T O::*> {
    using Type = O;
  };

  template <typename Owner, typename S>
  static decltype(auto) Sub(S& s) {
    if constexpr (std::is_same_v<Owner, Settings>)
      return (s);
    else if constexpr (std::is_same_v<Owner, TuiSettings>)
      return (s.tui);
    else if constexpr (std::is_same_v<Owner, TerminalSettings>)
      return (s.tui.terminal);
    else if constexpr (std::is_same_v<Owner, ImageSettings>)
      return (s.tui.images);
    else
      static_assert(false, "unsupported settings owner");
  }

  template <auto Mem, auto PatchMem, bool Redraw = false>
  static Descriptor BoolField(std::string_view key, std::string_view label,
                              std::string_view desc) {
    using O = typename MemberOwner<decltype(Mem)>::Type;
    return {key, label, desc,
            [](const TuiController& c) {
              return BoolStr(Sub<O>(c.EffectiveSettings()).*Mem);
            },
            [](TuiController& c, Outcome& o) {
              const bool next = !(Sub<O>(c.EffectiveSettings()).*Mem);
              o.patch.*PatchMem = next;
              o.redraw = Redraw;
              o.status = BoolStr(next);
              o.apply_local = [&c, next]() {
                Sub<O>(c.local_settings_).*Mem = next;
              };
            }};
  }

  template <auto Mem, auto PatchMem, const auto& Values, bool Redraw = false,
            bool Header = false,
            void (*OnLocal)(DifferentialRenderer&,
                            const std::string&) = nullptr>
  static Descriptor CycleStrField(std::string_view key, std::string_view label,
                                  std::string_view desc) {
    using O = typename MemberOwner<decltype(Mem)>::Type;
    return {
        key, label, desc,
        [](const TuiController& c) {
          return Sub<O>(c.EffectiveSettings()).*Mem;
        },
        [](TuiController& c, Outcome& o) {
          const std::string next{CycleIn(
              std::string_view{Sub<O>(c.EffectiveSettings()).*Mem}, Values)};
          o.patch.*PatchMem = next;
          o.redraw = Redraw;
          o.header = Header;
          o.status = next;
          o.apply_local = [&c, next]() {
            Sub<O>(c.local_settings_).*Mem = next;
            if constexpr (OnLocal != nullptr) OnLocal(c.renderer_, next);
          };
        }};
  }

  template <auto Mem, auto PatchMem, const auto& Values, bool Redraw = false>
  static Descriptor CycleUintField(std::string_view key, std::string_view label,
                                   std::string_view desc) {
    using O = typename MemberOwner<decltype(Mem)>::Type;
    return {key, label, desc,
            [](const TuiController& c) {
              return std::to_string(Sub<O>(c.EffectiveSettings()).*Mem);
            },
            [](TuiController& c, Outcome& o) {
              const std::uint32_t next =
                  CycleIn(Sub<O>(c.EffectiveSettings()).*Mem, Values);
              o.patch.*PatchMem = next;
              o.redraw = Redraw;
              o.status = std::to_string(next);
              o.apply_local = [&c, next]() {
                Sub<O>(c.local_settings_).*Mem = next;
              };
            }};
  }

  template <auto BaseMem, auto PatchMem, typename Cmd>
  static Descriptor SessionBoolField(std::string_view key,
                                     std::string_view label,
                                     std::string_view desc) {
    return {key, label, desc,
            [](const TuiController& c) { return BoolStr(c.base_.*BaseMem); },
            [](TuiController& c, Outcome& o) {
              const bool next = !(c.base_.*BaseMem);
              o.patch.*PatchMem = next;
              o.status = BoolStr(next);
              o.apply_local = [&c, next]() {
                (void)c.channel_.Submit(
                    pike::session::SessionCommand{Cmd{.enabled = next}});
              };
            }};
  }

  template <auto BaseMem, auto PatchMem, auto CmdMem>
  static Descriptor QueueModeField(std::string_view key, std::string_view label,
                                   std::string_view desc) {
    return {key, label, desc,
            [](const TuiController& c) { return c.base_.*BaseMem; },
            [](TuiController& c, Outcome& o) {
              const auto next =
                  (c.base_.*BaseMem) == "all"
                      ? pike::config::QueueDeliveryMode::kOneAtATime
                      : pike::config::QueueDeliveryMode::kAll;
              o.patch.*PatchMem = next;
              o.status = std::string{pike::config::QueueDeliveryModeName(next)};
              o.apply_local = [&c, next]() {
                pike::session::SetQueueMode cmd;
                cmd.*CmdMem = next;
                (void)c.channel_.Submit(pike::session::SessionCommand{cmd});
              };
            }};
  }

  template <typename MakeTask, typename OnDone>
  static void StartSlotTask(TuiController& self, pike::CancelSlot& slot,
                            MakeTask&& make_task, OnDone&& on_done) {
    const auto gen = slot.Begin();
    const auto weak = self.lifetime_.Weak();
    auto task = std::forward<MakeTask>(make_task)(slot.cancel.Token());
    slot.AttachOp(
        gen,
        pike::StartTask(self.channel_.Loop(), std::move(task),
                        [weak, gen, &slot,
                         fn = std::forward<OnDone>(on_done)](auto res) mutable {
                          auto* c = weak.Get();
                          if (!c || !slot.IsCurrent(gen)) return;
                          slot.Clear(gen);
                          fn(*c, std::move(res));
                        }));
  }

  struct SlashHandler {
    std::string_view name;
    void (*run)(TuiController&, const std::string&);
  };
  static const SlashHandler* FindSlashHandler(std::string_view cmd);
  static const std::array<Descriptor, 28>& Descriptors();
};

namespace {

using Patch = pike::config::UserSettingsPatch;

// Accepts a quoted path ('...' or "...") or the first whitespace-delimited
// token after the slash command.
// Returns nullopt for empty or unterminated-quoted input.
[[nodiscard]] std::optional<std::string> ParseSlashPathArgument(
    std::string_view args) {
  const std::string trimmed = TrimAscii(args);
  if (trimmed.empty()) return std::nullopt;
  if (trimmed.front() == '"' || trimmed.front() == '\'') {
    const std::size_t close = trimmed.find(trimmed.front(), 1);
    if (close == std::string_view::npos) return std::nullopt;
    return std::string{trimmed.substr(1, close - 1)};
  }
  const std::size_t ws = trimmed.find_first_of(" \t\r\n\f\v");
  if (ws == std::string_view::npos) return std::string{trimmed};
  return std::string{trimmed.substr(0, ws)};
}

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
  std::vector<std::string> names{"system", "dark", "light"}, extras;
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

constexpr std::array<std::string_view, 3> kScrollbarModes = {"auto", "always",
                                                             "hidden"};
constexpr std::array<std::string_view, 6> kWheelLines = {"auto", "1", "2",
                                                         "3",    "5", "10"};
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

}  // namespace

const std::array<TuiCommandOps::Descriptor, 28>& TuiCommandOps::Descriptors() {
  static const std::array<Descriptor, 28> kDescs = {{
      {"theme", "Theme", "Color theme for the interface",
       [](const TuiController& c) { return c.active_theme_selector_; },
       nullptr},
      {"model_thinking_levels", "Default thinking level per model",
       "Override the default thinking level for specific models",
       [](const TuiController& c) {
         const auto n = c.EffectiveSettings().tui.model_thinking_levels.size();
         return n == 0 ? std::string{"none"}
                       : (std::to_string(n) + " configured");
       },
       nullptr},
      {"default_thinking", "Thinking level",
       "Reasoning level for models that support extended thinking",
       [](const TuiController& c) { return c.base_.thinking_level; }, nullptr},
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
       [](const TuiController& c) {
         return FormatHttpIdleTimeout(
             c.EffectiveSettings().http_idle_timeout_ms);
       },
       [](TuiController& c, Outcome& o) {
         const auto next = CycleIn(
             c.EffectiveSettings().http_idle_timeout_ms.value_or(300000ULL),
             kHttpTimeouts);
         o.patch.http_idle_timeout_ms = next;
         o.status = FormatHttpIdleTimeout(next);
         o.apply_local = [&c, next]() {
           c.local_settings_.http_idle_timeout_ms = next;
         };
       }},
      {"hide_thinking_block", "Hide thinking",
       "Hide thinking blocks in assistant responses",
       [](const TuiController& c) { return BoolStr(c.hide_thinking_); },
       [](TuiController& c, Outcome& o) {
         const bool next = !c.hide_thinking_;
         o.patch.hide_thinking_block = next;
         o.redraw = true;
         o.status = BoolStr(next);
         o.apply_post = [&c, next]() { c.hide_thinking_ = next; };
       }},
      CycleStrField<&TuiSettings::quiet_startup, &Patch::quiet_startup,
                    kQuietModes, /*Redraw=*/false, /*Header=*/true>(
          "quiet_startup", "Quiet startup",
          "Disable verbose printing at startup (header: keep startup header)"),
      {"default_project_trust", "Default project trust",
       "Fallback behavior when no saved trust decision applies",
       [](const TuiController& c) {
         return TrustLabel(c.EffectiveSettings().default_project_trust);
       },
       [](TuiController& c, Outcome& o) {
         const auto next = CycleIn(c.EffectiveSettings().default_project_trust,
                                   kTrustDefaults);
         o.patch.default_project_trust = next;
         o.status = TrustLabel(next);
         o.apply_local = [&c, next]() {
           c.local_settings_.default_project_trust = next;
         };
       }},
      CycleStrField<&TuiSettings::double_escape_action,
                    &Patch::double_escape_action, kDoubleEscModes>(
          "double_escape_action", "Double-escape action",
          "Action when pressing Escape twice with empty editor"),
      CycleStrField<&TuiSettings::tree_filter_mode, &Patch::tree_filter_mode,
                    kTreeFilterModes>("tree_filter_mode", "Tree filter mode",
                                      "Default filter when opening /tree"),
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
       [](const TuiController& c) { return BoolStr(c.caps_.hardware_cursor); },
       [](TuiController& c, Outcome& o) {
         const bool next = !c.caps_.hardware_cursor;
         o.patch.show_hardware_cursor = next;
         o.status = BoolStr(next);
         o.apply_post = [&c, next]() {
           c.caps_.hardware_cursor = next;
           c.renderer_.SetCapabilities(c.caps_);
         };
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
       [](const TuiController& c) {
         return std::to_string(c.overlays_.AutocompleteMaxVisible());
       },
       [](TuiController& c, Outcome& o) {
         const auto next = CycleIn(
             static_cast<std::uint32_t>(c.overlays_.AutocompleteMaxVisible()),
             kAutocompleteMaxes);
         o.patch.autocomplete_max_visible = next;
         o.status = std::to_string(next);
         o.apply_post = [&c, next]() {
           c.overlays_.SetAutocompleteMaxVisible(static_cast<int>(next));
         };
       }},
      {"clear_on_shrink", "Clear on shrink",
       "Clear empty rows when content shrinks (may cause flicker)",
       [](const TuiController& c) { return BoolStr(c.caps_.clear_on_shrink); },
       [](TuiController& c, Outcome& o) {
         const bool next = !c.caps_.clear_on_shrink;
         o.patch.clear_on_shrink = next;
         o.status = BoolStr(next);
         o.apply_post = [&c, next]() {
           c.caps_.clear_on_shrink = next;
           c.renderer_.SetCapabilities(c.caps_);
         };
       }},
      BoolField<&TerminalSettings::show_terminal_progress,
                &Patch::show_terminal_progress>(
          "show_terminal_progress", "Terminal progress",
          "Show OSC 9;4 progress indicators in the terminal tab bar"),
      {"tui_mode", "TUI mode",
       "Interface layout; regular mode uses the terminal's normal scrollback",
       [](const TuiController& c) {
         return std::string{c.renderer_.mode() == TuiMode::kFullscreen
                                ? "fullscreen"
                                : "regular"};
       },
       [](TuiController& c, Outcome& o) {
         const TuiMode next = c.renderer_.mode() == TuiMode::kFullscreen
                                  ? TuiMode::kRegular
                                  : TuiMode::kFullscreen;
         const std::string str =
             next == TuiMode::kFullscreen ? "fullscreen" : "regular";
         o.patch.tui_mode = str;
         o.status = str;
         o.apply_local = [&c, str]() { c.local_settings_.tui.mode = str; };
         o.apply_post = [&c, next]() { c.renderer_.SetMode(next); };
       }},
      CycleStrField<&TuiSettings::fullscreen_exit_output,
                    &Patch::fullscreen_exit_output, kExitOutputs, false, false,
                    [](DifferentialRenderer& r, const std::string& v) {
                      r.SetExitOutput(ParseExitOutput(v));
                    }>(
          "fullscreen_exit_output", "Fullscreen exit output",
          "Print the transcript or resume hint when exiting fullscreen mode"),
      CycleStrField<&TuiSettings::fullscreen_scrollbar,
                    &Patch::fullscreen_scrollbar, kScrollbarModes, false, false,
                    [](DifferentialRenderer& r, const std::string& v) {
                      r.viewport().SetScrollbarMode(ParseScrollbarMode(v));
                    }>("fullscreen_scrollbar", "Fullscreen scrollbar",
                       "Scrollbar behavior in fullscreen mode"),
      {"fullscreen_copy_on_select", "Fullscreen copy on select",
       "Automatically copy selected text in fullscreen mode",
       [](const TuiController& c) {
         return BoolStr(c.renderer_.viewport().copy_on_select());
       },
       [](TuiController& c, Outcome& o) {
         const bool next = !c.renderer_.viewport().copy_on_select();
         o.patch.fullscreen_copy_on_select = next;
         o.status = BoolStr(next);
         o.apply_local = [&c, next]() {
           c.local_settings_.tui.fullscreen_copy_on_select = next;
           c.renderer_.viewport().SetCopyOnSelect(next);
         };
       }},
      CycleStrField<
          &TuiSettings::fullscreen_wheel_scroll_lines,
          &Patch::fullscreen_wheel_scroll_lines, kWheelLines, false, false,
          [](DifferentialRenderer& r, const std::string& v) {
            r.viewport().SetWheelScrollLines(ParseWheelScrollLines(v));
          }>("fullscreen_wheel_scroll_lines", "Fullscreen wheel scrolling",
             "Lines per mouse-wheel event in fullscreen mode; 'auto' "
             "scales velocity"),
  }};
  return kDescs;
}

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

void TuiController::SyncThemeWatcher() {
  if (!theme_watcher_) return;
  if (active_theme_file_path_.empty()) {
    theme_watcher_->Stop();
    return;
  }
  const auto weak = lifetime_.Weak();
  theme_watcher_->Watch(active_theme_file_path_, [weak]() {
    auto* self = weak.Get();
    if (!self || self->exit_requested_) return;
    std::string diag;
    self->ApplyResolvedTheme(self->active_theme_selector_, /*full_redraw=*/true,
                             &diag);
    if (!diag.empty()) self->SetTransientStatus(std::move(diag));
    self->Render();
  });
}

void TuiController::ApplyResolvedTheme(std::string_view selector,
                                       bool full_redraw,
                                       std::string* diag_out) {
  std::string resolved_path;
  theme_ = Theme::Resolve(selector, base_.resources.themes, terminal_colors_,
                          caps_.true_color, diag_out, terminal_appearance_hint_,
                          &resolved_path);
  active_theme_file_path_ = std::move(resolved_path);
  SyncThemeWatcher();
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

void TuiController::RestoreQueuedPromptsToEditor(bool quiet_if_empty) {
  if (base_.queued_prompts.empty()) {
    if (!quiet_if_empty) {
      SetTransientStatus("no queued prompts to restore");
      Render();
    }
    return;
  }
  std::vector<std::string> parts;
  parts.reserve(base_.queued_prompts.size() + 1U);
  for (const auto d : {pike::session::PromptDelivery::kSteer,
                       pike::session::PromptDelivery::kFollowUp}) {
    for (const auto& qp : base_.queued_prompts) {
      if (qp.delivery == d) parts.push_back(qp.text);
    }
  }
  if (const std::string cur = editor_.ExpandedText(); !TrimAscii(cur).empty()) {
    parts.push_back(cur);
  }
  if (!SubmitCmd(pike::session::ClearQueuedPrompts{})) {
    if (!quiet_if_empty) Render();
    return;
  }
  editor_.SetText(JoinStrings(parts, "\n\n"), kEditorEnd);
  ResetHistoryCursor(history_cursor_, history_);
  if (!quiet_if_empty) {
    SetTransientStatus("restored queued prompts to editor");
    Render();
  }
}

void TuiController::DequeuePromptsToEditor() {
  RestoreQueuedPromptsToEditor(/*quiet_if_empty=*/false);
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
  if (!cycled) {
    SetPersistentStatus(ResultMessage(cycled.error()));
  } else {
    // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
    // track nested optional indirection through **.
    const auto& level = *cycled;
    if (!level.has_value())
      SetTransientStatus("model does not support thinking levels");
    else
      SetTransientStatus("thinking=" +
                         std::string{pike::ai::ThinkingLevelName(*level)});
  }
  Render();
}

void TuiController::CycleModel(int delta) {
  auto cycled = channel_.CycleModel(/*backward=*/delta < 0);
  if (!cycled) {
    SetPersistentStatus(ResultMessage(cycled.error()));
    return Render();
  }
  // Bind a local so the guard and the dereference name the same object:
  // clang-tidy-19's bugprone-unchecked-optional-access cannot track nested
  // optional indirection through **.
  const auto& cycled_opt = *cycled;
  if (!cycled_opt.has_value()) {
    SetTransientStatus(channel_.Models().Catalog().ScopedModels().empty()
                           ? "only one model available"
                           : "only one model in scope");
    return Render();
  }
  const auto& res = *cycled_opt;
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

std::string TuiController::ProjectOverrideNote(const Patch& patch) const {
  if (base_.resources.config_dir.empty()) return {};
  const auto& now = base_.resources.settings;
  std::string kept;
  const auto check = [&](const auto& saved, const auto& configured,
                         const auto& name) {
    if (saved && configured != *saved) kept = name(configured);
  };
  const auto bool_name = [](bool v) { return v ? "true" : "false"; };
  check(patch.auto_compaction_enabled, now.compaction.enabled, bool_name);
  check(patch.auto_retry_enabled, now.retry.enabled, bool_name);
  check(patch.steering_mode, now.steering_mode,
        pike::config::QueueDeliveryModeName);
  check(patch.follow_up_mode, now.follow_up_mode,
        pike::config::QueueDeliveryModeName);
  const auto text = [](const std::string& v) { return v; };
  check(patch.default_thinking, now.default_thinking.value_or("off"), text);
  check(patch.default_provider, now.tui.default_provider.value_or(""), text);
  check(patch.default_model, now.default_model.value_or(""), text);
  for (const auto& [model, saved] : patch.model_thinking_levels) {
    const auto it = now.tui.model_thinking_levels.find(model);
    const auto configured = it != now.tui.model_thinking_levels.end()
                                ? std::optional{it->second}
                                : std::nullopt;
    if (configured && configured != saved) kept = *configured;
  }
  return kept.empty()
             ? kept
             : " (saved; this project's config keeps new sessions at " + kept +
                   ")";
}

void TuiController::SelectModelImpl(std::string_view provider,
                                    const std::string& model_id,
                                    bool save_default) {
  const std::string previous_thinking = base_.thinking_level;
  if (SubmitCmd(pike::session::SwitchModel{.model = model_id})) {
    auto info = CurrentModelInfo();
    std::string prov =
        !provider.empty()
            ? std::string{provider}
            : (save_default
                   ? std::string{CurrentProviderName()}
                   : ((info && info->id == model_id) ? info->provider : ""));
    if (!info || info->id != model_id || prov.empty()) {
      for (const auto& m : AvailableChatModels()) {
        if (m.id == model_id && (prov.empty() || m.provider == prov)) {
          info = m;
          if (prov.empty()) prov = m.provider;
          break;
        }
      }
    }
    std::string msg = "model=" + model_id;
    if (base_.thinking_level != previous_thinking) {
      msg += " (thinking=" + base_.thinking_level + ")";
    }
    bool saved = true;
    if (save_default) {
      Patch patch;
      patch.default_provider = prov;
      patch.default_model = model_id;
      saved = PersistSettings(patch, [&]() {
        local_settings_.tui.default_provider = prov;
        local_settings_.default_model = model_id;
      });
      const std::string note = ProjectOverrideNote(patch);
      msg += note.empty() ? " (saved as default)" : note;
    }
    // A failed save has already put its error in the status line.
    if (saved) SetTransientStatus(std::move(msg));
  }
  overlays_.Close();
  Render();
}

void TuiController::SelectModel(const std::string& model) {
  SelectModelImpl({}, model, /*save_default=*/false);
}

void TuiController::SelectDefaultModel(const std::string& provider,
                                       const std::string& model_id) {
  SelectModelImpl(provider, model_id, /*save_default=*/true);
}

void TuiController::SaveDefaultThinking(pike::ai::ThinkingLevel level) {
  if (!SubmitCmd(pike::session::SetThinkingLevel{.level = level}))
    return Render();
  const std::string name{pike::ai::ThinkingLevelName(level)};
  auto [prov, id] = CurrentProviderAndModel();
  if (id.empty()) id = base_.model;
  const std::string key = MakeFullModelId(prov, id);
  const bool has_ov =
      !key.empty() &&
      EffectiveSettings().tui.model_thinking_levels.contains(key);
  Patch patch;
  if (has_ov)
    patch.model_thinking_levels.emplace(key, name);
  else
    patch.default_thinking = name;
  if (PersistSettings(patch, [&]() {
        if (has_ov)
          local_settings_.tui.model_thinking_levels[key] = name;
        else
          local_settings_.default_thinking = name;
      })) {
    const std::string note = ProjectOverrideNote(patch);
    SetTransientStatus("thinking=" + name +
                       (note.empty() ? " (saved as default)" : note));
  }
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
    return Render();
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
  const auto level_str = level ? std::optional<std::string>{std::string{
                                     pike::ai::ThinkingLevelName(*level)}}
                               : std::nullopt;
  Patch patch;
  patch.model_thinking_levels.emplace(key, level_str);
  if (!PersistSettings(patch, [&]() {
        if (level_str)
          local_settings_.tui.model_thinking_levels[key] = *level_str;
        else
          local_settings_.tui.model_thinking_levels.erase(key);
      })) {
    return Render();
  }
  const std::string note = ProjectOverrideNote(patch);
  if (level) {
    SetTransientStatus(key + " thinking=" + *level_str + note);
    const auto [cp, cid] = CurrentProviderAndModel();
    if (cid == model_id && (provider.empty() || cp.empty() || cp == provider)) {
      (void)channel_.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = *level}});
    }
  } else {
    SetTransientStatus("cleared thinking override for " + key + note);
  }
  RefreshSettingsOverlayIfOpen();
  Render();
}

void TuiController::SelectModelByPattern(const std::string& pattern) {
  if (const auto avail = AvailableChatModels(); !avail.empty()) {
    const auto res = pike::ai::ResolveCliModel(pattern, avail, std::nullopt);
    if (!res.error.empty()) {
      SetPersistentStatus(res.error);
      return Render();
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

namespace {

pike::Task<pike::Result<WorkspaceFileIndex>> ScanWorkspaceFilesTask(
    pike::OffloadPool& pool, std::string root, FileSearchLimits limits,
    pike::CancelToken token) {
  co_return co_await pool.Run(
      [r = std::move(root), limits]() -> pike::Result<WorkspaceFileIndex> {
        return ScanWorkspaceFiles(r, limits);
      },
      std::move(token));
}

std::vector<SkillCompletionOption> InvocableSkillOptions(
    const pike::session::ReadModelBase& base) {
  std::vector<SkillCompletionOption> skills;
  skills.reserve(base.resources.skills.size());
  for (const auto& s : base.resources.skills) {
    if (!s.user_invocable) continue;
    if (std::ranges::find(base.resources.disabled_skills, s.name) !=
        base.resources.disabled_skills.end()) {
      continue;
    }
    skills.push_back({s.name, s.description});
  }
  return skills;
}

}  // namespace

void TuiController::InvalidateWorkspaceFileCache() noexcept {
  workspace_scan_slot_.Cancel();
  workspace_scan_root_.clear();
  workspace_scan_allow_exact_ = false;
  workspace_file_cache_.reset();
  workspace_file_cache_expires_ = {};
}

void TuiController::ApplyCompletionItems(const CompletionRequest& req,
                                         std::vector<CompletionItem> items,
                                         bool allow_exact) {
  if (items.empty()) return overlays_.CloseCompletion();
  const bool exact_slash =
      req.kind == CompletionRequest::Kind::kSlashCommand &&
      items.front().insert == req.token &&
      std::none_of(items.begin() + 1, items.end(), [&](const auto& it) {
        return it.insert.starts_with(req.token);
      });
  if (!allow_exact &&
      (exact_slash ||
       std::none_of(items.begin(), items.end(),
                    [&](const auto& it) { return it.insert != req.token; }))) {
    return overlays_.CloseCompletion();
  }
  overlays_.OpenCompletion(req, std::move(items));
}

void TuiController::RefreshCompletion(bool allow_exact) {
  if (overlays_.IsModalOpen()) return;
  const auto req = DetectCompletion(editor_.text(), editor_.cursor());
  if (!req) return overlays_.CloseCompletion();
  if (req->kind == CompletionRequest::Kind::kSlashCommand) {
    const auto rcs = pike::session::ListResourceCommands(base_);
    std::vector<ExtraSlashCommand> extras;
    extras.reserve(rcs.size());
    for (const auto& rc : rcs) extras.push_back({rc.name, rc.description});
    return ApplyCompletionItems(*req, CompleteSlashCommands(req->token, extras),
                                allow_exact);
  }
  if (req->kind == CompletionRequest::Kind::kSkill) {
    return ApplyCompletionItems(
        *req, CompleteSkills(req->token, InvocableSkillOptions(base_)),
        allow_exact);
  }
  const std::string ws_root{channel_.WorkspaceRoot()};
  const bool explicit_path =
      !req->token.empty() &&
      (req->token.front() == '/' || req->token.front() == '~' ||
       req->token.front() == '.' ||
       (!req->at_prefix && req->token.find('/') != std::string::npos));
  if (explicit_path) {
    return ApplyCompletionItems(
        *req, CompleteFilePaths(req->token, ws_root, completion_limits_),
        allow_exact);
  }
  if (ws_root.empty()) return overlays_.CloseCompletion();
  const auto now = pike::EventLoop::Now();
  if (workspace_file_cache_ && workspace_file_cache_->root == ws_root &&
      now < workspace_file_cache_expires_) {
    return ApplyCompletionItems(
        *req,
        FilterWorkspaceFiles(req->token, *workspace_file_cache_,
                             completion_limits_.max_results),
        allow_exact);
  }
  if (workspace_scan_slot_.Active() && workspace_scan_root_ == ws_root) {
    workspace_scan_allow_exact_ = workspace_scan_allow_exact_ || allow_exact;
    return;
  }
  workspace_scan_root_ = ws_root;
  workspace_scan_allow_exact_ = allow_exact;
  const FileSearchLimits limits = completion_limits_;
  const auto weak = lifetime_.Weak();
  auto& offload = channel_.Offload();
  (void)workspace_scan_slot_.Start(
      channel_.Loop(),
      [&offload, ws_root, limits](pike::CancelToken tok) {
        return ScanWorkspaceFilesTask(offload, ws_root, limits, std::move(tok));
      },
      [weak, ws_root](pike::Result<WorkspaceFileIndex> res) {
        auto* self = weak.Get();
        if (!self || self->exit_requested_) return;
        const bool want_exact =
            std::exchange(self->workspace_scan_allow_exact_, false);
        self->workspace_scan_root_.clear();
        if (!res || self->channel_.WorkspaceRoot() != ws_root) return;
        self->workspace_file_cache_ = std::move(*res);
        self->workspace_file_cache_expires_ =
            pike::EventLoop::Now() + std::chrono::seconds{5};
        self->RefreshCompletion(want_exact);
        self->Render();
      });
}

void TuiController::SubmitPromptLine(const std::string& line,
                                     pike::session::PromptDelivery delivery) {
  const bool queued = base_.status == pike::session::SessionStatus::kRunning;
  auto attachments = std::move(pending_attachments_);
  auto image_meta = std::move(pending_image_meta_);
  auto invoked_skills =
      ExtractSkillMentions(line, InvocableSkillOptions(base_));
  ClearEditor();
  if (queued) {
    SetTransientStatus(delivery == pike::session::PromptDelivery::kFollowUp
                           ? "follow-up queued"
                           : "steering queued");
  } else {
    ClearStatus();
  }
  const auto runs_before = base_.prompt_runs;
  pike::session::SessionCommand cmd{
      pike::session::SubmitPrompt{.prompt = line,
                                  .attachments = std::move(attachments),
                                  .invoked_skills = std::move(invoked_skills),
                                  .delivery = delivery}};
  if (auto sub = channel_.Submit(cmd); !sub) {
    editor_.SetText(line, kEditorEnd);
    const bool aborted =
        base_.prompt_runs == runs_before + 1 &&
        base_.last_outcome == pike::session::RunOutcome::kAborted;
    if (!aborted) {
      auto& failed = std::get<pike::session::SubmitPrompt>(cmd);
      pending_attachments_ = std::move(failed.attachments);
      pending_image_meta_ = std::move(image_meta);
      SetPersistentStatus(ResultMessage(sub.error()));
    }
    RefreshCompletion(/*allow_exact=*/false);
    return Render();
  }
  if (!line.empty()) history_.Add(line);
  ResetHistoryCursor(history_cursor_, history_);
  Render();
}

void TuiController::SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
  const std::string line = TrimAscii(editor_.ExpandedText());
  if (line.empty() && pending_attachments_.empty()) return;
  if (!line.empty() && line.front() == '/') return HandleSlash(line, delivery);
  if (!line.empty() && line.front() == '!') {
    const bool excl = line.size() >= 2 && line[1] == '!';
    return HandleShell(line.substr(excl ? 2 : 1), excl);
  }
  SubmitPromptLine(line, delivery);
}

const TuiCommandOps::SlashHandler* TuiCommandOps::FindSlashHandler(
    std::string_view cmd) {
  static constexpr std::array<SlashHandler, 25> kHandlers = {{
      {"/quit", [](TuiController& c, const std::string&) { c.RequestExit(0); }},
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
      {"/thinking",
       [](TuiController& c, const std::string& a) {
         if (a.empty()) return c.OpenThinkingSelector();
         if (const auto p = pike::ai::ParseThinkingLevel(a))
           return c.SetThinkingLevel(*p);
         c.SetTransientStatus(
             "usage: /thinking [off|minimal|low|medium|high|xhigh|max]");
         c.Render();
       }},
      {"/name",
       [](TuiController& c, const std::string& a) {
         if (a.empty()) {
           c.SetTransientStatus(c.base_.session_name.empty()
                                    ? "session has no name (use /name <name>)"
                                    : "session name: " + c.base_.session_name);
         } else {
           c.ReportActionStatus(c.channel_.Submit(pike::session::SessionCommand{
                                    pike::session::SetSessionName{.name = a}}),
                                "session named: " + a);
         }
         c.Render();
       }},
      {"/session",
       [](TuiController& c, const std::string&) { c.ShowSessionStats(); }},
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
         const auto path = ParseSlashPathArgument(a);
         if (!path.has_value()) {
           c.SetTransientStatus("usage: /import <path.jsonl>");
           c.Render();
         } else if (!c.SubmitCmd(
                        pike::session::ImportSession{.input_path = *path})) {
           c.Render();
         }
       }},
      {"/export",
       [](TuiController& c, const std::string& a) {
         const auto path = ParseSlashPathArgument(a);
         c.SubmitCmdAndRender(pike::session::ExportSession{
             .output_path = path.value_or(""),
             .format = pike::session::ExportSessionFormat::kAuto,
             .theme = c.theme_.ExportTheme(),
         });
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
       [](TuiController& c, const std::string& a) {
         if (a.empty()) return c.OpenTrustSelector();
         const auto act = ParseProjectTrustAction(a);
         if (!act) {
           c.SetTransientStatus(
               "usage: /trust "
               "[approve|parent|session|deny|deny_session|clear]");
           return c.Render();
         }
         c.SubmitCmdAndRender(pike::session::SetProjectTrust{.action = *act});
       }},
      {"/mcp",
       [](TuiController& c, const std::string& a) {
         a.empty() ? c.OpenMcpOverlay() : c.HandleMcpSubcommand(a);
       }},
      {"/login",
       [](TuiController& c, const std::string& a) { c.OpenLoginOverlay(a); }},
      {"/logout",
       [](TuiController& c, const std::string& a) {
         a.empty() ? c.OpenLogoutOverlay() : c.ProviderLogout(a);
       }},
  }};
  for (const auto& h : kHandlers) {
    if (h.name == cmd) return &h;
  }
  return nullptr;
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
      return Render();
    }
    if (const auto* h = TuiCommandOps::FindSlashHandler(cmd)) {
      if (cmd != "/quit") ClearEditor();
      return h->run(*this, arg);
    }
  }
  // Unmatched `/...` tokens (absolute paths like `/home/...` or prompt
  // templates expanded by Headless Core) are sent as ordinary prompt text.
  return SubmitPromptLine(line, delivery);
}

void TuiController::ShowSessionStats() {
  if (!EnsureHistoryHydrated()) return;
  const auto u = pike::session::ComputeSessionStats(base_, CurrentModelInfo());
  std::string cost = "—";
  if (u.has_known_cost) {
    std::array<char, 32> b{};
    std::snprintf(b.data(), b.size(), "$%.4f", u.total_cost_usd);
    cost = b.data();
    if (u.cost_source == pike::ai::CostSource::kEstimated) {
      cost += " (estimated)";
    }
    if (u.list_cost_usd && *u.list_cost_usd > u.total_cost_usd * 1.01) {
      std::array<char, 48> lb{};
      std::snprintf(lb.data(), lb.size(), " · list $%.4f", *u.list_cost_usd);
      cost += lb.data();
    }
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
        return Render();
      }
      cmd.action = pike::session::McpAction::kSetExposure;
      cmd.server = rest.substr(0, sp2);
      cmd.exposure = TrimAscii(rest.substr(sp2 + 1));
    } else {
      SetTransientStatus(
          "usage: /mcp [status|reconnect [srv]|enable <srv>|disable <srv>|"
          "exposure <srv> <mode>|logout <srv>]");
      return Render();
    }
  }
  SubmitCmdAndRender(std::move(cmd));
}

void TuiController::HandleShell(std::string command,
                                bool exclude_from_context) {
  command = TrimAscii(command);
  if (command.empty()) {
    SetTransientStatus("usage: !<shell command> or !!<shell command>");
    return Render();
  }
  if (base_.status != pike::session::SessionStatus::kIdle) {
    SetTransientStatus("a run is active; Esc/Ctrl+C interrupts");
    return Render();
  }
  const std::string history_entry =
      (exclude_from_context ? "!!" : "!") + command;
  ClearEditor();
  SetTransientStatus("running shell command");
  const std::string copy = command;
  if (SubmitCmd(pike::session::RunUserBash{
          .command = std::move(command),
          .exclude_from_context = exclude_from_context})) {
    history_.Add(history_entry);
    ResetHistoryCursor(history_cursor_, history_);
    OnUserBashStarted(copy, exclude_from_context);
  }
  Render();
}

void TuiController::InterruptRun() {
  const bool was_branch_summarizing = branch_summarizing_;
  ClearTransientStatus();
  if (was_branch_summarizing) {
    branch_summarizing_ = false;
    branch_summary_baseline_err_.reset();
    SyncSpinnerTimer();
    SyncTerminalProgress();
    UpdateProgramStatus();
  }
  SubmitCmdAndRender(pike::session::InterruptRun{});
  if (was_branch_summarizing) {
    SetTransientStatus("branch summarization cancelled");
    Render();
  }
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
  auto is_valid_dir = [](const std::string& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::path{p}, ec) && !ec;
  };
  std::string current_cwd = EffectiveCwd();
  if (!is_valid_dir(current_cwd)) {
    if (is_valid_dir(launch_workspace_root_)) {
      current_cwd = launch_workspace_root_;
    } else if (std::string ws{channel_.WorkspaceRoot()}; is_valid_dir(ws)) {
      current_cwd = std::move(ws);
    } else {
      std::error_code ec;
      const auto proc_cwd = std::filesystem::current_path(ec);
      if (!ec && !proc_cwd.empty()) current_cwd = proc_cwd.string();
    }
  }
  const std::string session_dir = !base_.session_dir.empty()
                                      ? base_.session_dir
                                      : std::string{channel_.SessionDir()};
  if (const auto resolved = pike::session::ResolveSessionPath(
          session_path_or_id, current_cwd, session_dir);
      resolved &&
      resolved->kind != pike::session::ResolvedSessionPath::Kind::kNotFound &&
      !resolved->cwd.empty()) {
    std::error_code ec;
    const bool dir_exists = std::filesystem::is_directory(
                                std::filesystem::path{resolved->cwd}, ec) &&
                            !ec;
    if (!dir_exists) {
      pending_missing_cwd_resume_ = PendingMissingCwdResume{
          .session_path =
              resolved->path.empty() ? session_path_or_id : resolved->path,
          .missing_cwd = resolved->cwd,
          .fallback_cwd = current_cwd,
          .session_dir = session_dir,
      };
      const std::string fallback_disp = ShortenHomePath(current_cwd);
      const std::string missing_disp = ShortenHomePath(resolved->cwd);
      overlays_.OpenSimpleSelector(
          SimpleSelectorKind::kMissingSessionCwd,
          {{"Continue in " + fallback_disp + " (asks again next time)",
            "continue", ""},
           {"Fork into " + fallback_disp + " (new session ID, original kept)",
            "fork", ""},
           {"Cancel", "cancel", ""}},
          "Session cwd does not exist: " + missing_disp);
      Render();
      return;
    }
  }
  if (!ResumeSession(session_path_or_id)) {
    Render();
  }
}

bool TuiController::ResumeSession(const std::string& session_path_or_id) {
  // Under `pike --resume` the first session picked is the one being launched.
  const bool launching = open_resume_picker_ && base_.records.empty();
  return SubmitCmd(
      pike::session::ResumeSession{.session_path_or_id = session_path_or_id,
                                   .keep_launch_choices = launching});
}

void TuiController::ResolveMissingSessionCwd(const std::string& action) {
  auto pending = std::exchange(pending_missing_cwd_resume_, std::nullopt);
  if (!pending || action == "cancel") {
    SetTransientStatus("session resume cancelled");
    Render();
    return;
  }
  if (action == "continue") {
    pending_continue_cwd_override_ = pending->fallback_cwd;
    if (!ResumeSession(pending->session_path)) {
      pending_continue_cwd_override_.reset();
      Render();
      return;
    }
    SetTransientStatus("resumed session " + ShortSessionId(base_.session_id) +
                       " (continuing in " +
                       ShortenHomePath(pending->fallback_cwd) + ")");
    Render();
    return;
  }
  if (action == "fork") {
    auto forked = pike::session::ForkPersistedSessionSnapshot(
        pending->session_path,
        {.target_cwd = pending->fallback_cwd,
         .target_session_dir = pending->session_dir},
        pending->fallback_cwd, pending->session_dir);
    if (!forked) {
      SetPersistentStatus(ResultMessage(forked.error()));
      Render();
      return;
    }
    if (!ResumeSession(forked->session_locator)) {
      Render();
      return;
    }
    SetTransientStatus("forked session " + ShortSessionId(forked->session_id) +
                       " into " + ShortenHomePath(pending->fallback_cwd));
    Render();
    return;
  }
  Render();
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
  auto in_sync = std::make_shared<bool>(true);
  TuiCommandOps::StartSlotTask(
      *this, active_model_refresh_op_,
      [this](pike::CancelToken token) {
        return channel_.Models().Catalog().Refresh(
            {.force_refresh = true, .save_cache = true}, std::move(token));
      },
      [in_sync](TuiController& self,
                pike::Result<pike::ai::CatalogRefreshReport> res) {
        if (!res) {
          self.SetPersistentStatus("model refresh failed: " +
                                   res.error().message);
        }
        if (*in_sync) return;
        auto avail = self.BuildAvailableModelsList();
        if (self.overlays_.ActiveKind() == OverlayKind::kModel) {
          self.overlays_.RefreshModel(
              std::move(avail), self.ScopedModelInfos(), "", res.has_value(),
              res ? ""
                  : ("Could not refresh model catalogs: " +
                     res.error().message));
          self.Render();
        } else if (self.overlays_.ActiveKind() == OverlayKind::kScopedModels) {
          self.overlays_.RefreshScopedModels(
              std::move(avail),
              res ? "" : "Model refresh failed; showing cached models.",
              res ? ThemeToken::kSuccess : ThemeToken::kWarning);
          self.Render();
        }
      });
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
  ScopedModelsOverlayInit init{.all_models = BuildAvailableModelsList()};
  std::unordered_map<std::string, std::string> by_short;
  for (const auto& m : init.all_models) {
    by_short.try_emplace(m.id, MakeFullModelId(m.provider, m.id));
  }
  const auto& cfg_en = EffectiveSettings().enabled_models;
  const auto rt_scoped = channel_.Models().Catalog().ScopedModels();
  if (!rt_scoped.empty()) {
    std::vector<std::string> ids;
    for (const auto& sm : rt_scoped) {
      ids.push_back(MakeFullModelId(sm.model.provider, sm.model.id));
    }
    init.enabled_ids = std::move(ids);
  } else if (!cfg_en.empty()) {
    std::vector<std::string> ids;
    for (const auto& pat : cfg_en) {
      const auto it = pat.find('/') == std::string::npos ? by_short.find(pat)
                                                         : by_short.end();
      ids.push_back(it != by_short.end() ? it->second : pat);
    }
    init.enabled_ids = std::move(ids);
  } else if (user_cleared_scoped_models_) {
    init.enabled_ids = std::vector<std::string>{};
  }
  overlays_.OpenScopedModels(std::move(init));
  Render();
  RefreshModelsAsync();
}

std::vector<SettingsItemSpec> TuiController::BuildSettingsItems() const {
  std::vector<SettingsItemSpec> out;
  out.reserve(TuiCommandOps::Descriptors().size());
  for (const auto& d : TuiCommandOps::Descriptors()) {
    out.push_back({std::string{d.key}, std::string{d.label}, d.get(*this),
                   std::string{d.description}});
  }
  return out;
}

void TuiController::RefreshSettingsOverlayIfOpen() {
  if (overlays_.ActiveKind() != OverlayKind::kSettings) return;
  const auto& eff = EffectiveSettings();
  overlays_.RefreshSettings(BuildSettingsItems(), eff.tui.model_thinking_levels,
                            eff.default_thinking.value_or("off"));
}

void TuiController::OpenSettingsOverlay() {
  const auto& s = EffectiveSettings();
  auto [prov, mid] = CurrentProviderAndModel();
  overlays_.OpenSettings(
      {.items = BuildSettingsItems(),
       .available_themes = CollectThemeNames(base_.resources.themes),
       .available_models = BuildAvailableModelsList(),
       .current_provider = std::move(prov),
       .current_model_id = std::move(mid),
       .default_provider = s.tui.default_provider.value_or(""),
       .default_model_id = s.default_model.value_or(""),
       .global_default_thinking = s.default_thinking.value_or("off"),
       .model_thinking_levels = s.tui.model_thinking_levels,
       .terminal_appearance = CurrentTerminalAppearance()});
  Render();
}

void TuiController::CycleSettingItem(const std::string& key) {
  TuiCommandOps::Outcome out;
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
    for (const auto& d : TuiCommandOps::Descriptors()) {
      if (d.key == key && d.cycle != nullptr) {
        d.cycle(*this, out);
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
    return Render();
  }
  out.status += ProjectOverrideNote(out.patch);
  if (out.apply_post) out.apply_post();
  if (out.patch.show_terminal_progress) UpdateProgramStatus();
  if (out.header) RefreshStartupHeader();
  if (out.redraw) {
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
  if (preserve_view && overlays_.ActiveKind() == OverlayKind::kSession) {
    overlays_.RefreshSession(std::move(list), all_dirs);
  } else {
    overlays_.OpenSession(std::move(list), all_dirs, base_.session_locator,
                          base_.session_id);
  }
  Render();
}

void TuiController::OpenTreeSelector(std::string_view initial_selected_id) {
  if (!EnsureHistoryHydrated()) return;
  overlays_.OpenTree(
      base_, ParseTreeFilterMode(EffectiveSettings().tui.tree_filter_mode),
      initial_selected_id);
  Render();
}

void TuiController::OpenForkSelector() {
  if (!EnsureHistoryHydrated()) return;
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
    overlays_.OpenSimpleSelector(SimpleSelectorKind::kFork, std::move(items));
  }
  Render();
}

void TuiController::OpenTrustSelector() {
  overlays_.OpenSimpleSelector(
      SimpleSelectorKind::kTrust,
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
  std::unordered_set<std::string> seen;
  for (auto& st : channel_.Models().Catalog().ProviderStatuses()) {
    seen.insert(st.name);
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
  for (const auto& info : pike::ai::BuiltinOAuthProviders()) {
    std::string oauth_name{info.name};
    if (seen.contains(oauth_name)) continue;
    ProviderOverlayEntry synthetic{};
    synthetic.status.name = std::move(oauth_name);
    synthetic.status.protocol =
        pike::ai::ProviderProtocol::kOpenAiChatCompletions;
    synthetic.status.protocol_name = std::string{pike::ai::ProviderProtocolName(
        pike::ai::ProviderProtocol::kOpenAiChatCompletions)};
    synthetic.status.is_preset = true;
    synthetic.status.ready = false;
    synthetic.status.configured = false;
    inactive.push_back(std::move(synthetic));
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

void TuiController::OpenLoginOverlay(std::string initial_query) {
  CancelActiveOAuthSession();
  const auto immediate = overlays_.OpenLogin(BuildProviderOverlayEntries(),
                                             std::move(initial_query));
  Render();
  if (immediate) {
    ProviderOAuthStart(immediate->name, immediate->device_code);
  }
}

void TuiController::OpenLogoutOverlay() {
  CancelActiveOAuthSession();
  std::vector<ProviderOverlayEntry> stored;
  for (auto& e : BuildProviderOverlayEntries()) {
    if (!e.is_add_custom &&
        (e.has_stored_key ||
         e.status.auth_source == pike::ai::ProviderAuthSource::kStored)) {
      stored.push_back(std::move(e));
    }
  }
  if (stored.empty()) {
    SetTransientStatus(
        "No stored credentials to remove (env vars & config.json unchanged)");
    Render();
    return;
  }
  overlays_.OpenLogout(std::move(stored));
  Render();
}

void TuiController::FailProviderAction(const pike::Error& err,
                                       ProviderOverlayMode return_mode) {
  SetPersistentStatus(ResultMessage(err));
  overlays_.SetProviderError(err.message, return_mode);
  Render();
}

void TuiController::FinishProviderOverlayUpdate(std::string banner,
                                                ThemeToken status_color,
                                                bool return_to_list) {
  status_color == ThemeToken::kError ? SetPersistentStatus(banner)
                                     : SetTransientStatus(banner);
  RefreshStartupHeader();
  if (overlays_.ActiveKind() == OverlayKind::kProvider) {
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
  overlays_.SetProviderProbing(std::move(probing_message));
  Render();
  TuiCommandOps::StartSlotTask(
      *this, active_provider_op_,
      [this, target = std::move(target)](pike::CancelToken token) mutable {
        return channel_.Models().Providers().Probe(
            std::move(target), {.save_cache = true}, std::move(token));
      },
      std::move(on_done));
}

void TuiController::ProbeSavedProvider(const std::string& name,
                                       std::string probing_msg,
                                       std::string ok_prefix,
                                       std::string fail_prefix,
                                       bool announce_auto_model) {
  RunProviderProbe(
      std::move(probing_msg), pike::ai::SavedProviderTarget{.name = name},
      [name, ok_prefix = std::move(ok_prefix),
       fail_prefix = std::move(fail_prefix),
       announce_auto_model](TuiController& self,
                            pike::Result<pike::ai::ProviderProbeResult> res) {
        if (res && res->ok) {
          self.provider_unreachable_reasons_.erase(name);
          self.provider_probe_notes_[name] = FormatProbeSummary(*res);
          const std::string& active = !self.base_.model.empty()
                                          ? self.base_.model
                                          : self.channel_.Snapshot().model;
          const std::string auto_note = (announce_auto_model && !active.empty())
                                            ? (" \u00b7 selected " + active)
                                            : "";
          self.FinishProviderOverlayUpdate(
              ok_prefix + FormatProbeSummary(*res) + auto_note,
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
  if (overlays_.ActiveKind() == OverlayKind::kModel) {
    overlays_.RefreshModel(BuildAvailableModelsList(), ScopedModelInfos(), "",
                           true, "");
  } else if (overlays_.ActiveKind() == OverlayKind::kScopedModels) {
    overlays_.RefreshScopedModels(BuildAvailableModelsList(), "",
                                  ThemeToken::kSuccess);
  } else if (overlays_.IsProviderListActive()) {
    overlays_.RefreshProvider(BuildProviderOverlayEntries(), {},
                              ThemeToken::kMuted, /*return_to_list=*/false);
  }
  Render();
}

void TuiController::ProviderLogin(const std::string& name,
                                  const std::string& api_key) {
  const bool announce_auto_model =
      base_.model.empty() || HasZeroReadyProviders();
  const auto weak = lifetime_.Weak();
  const auto saved = channel_.Models().Providers().Login(name, api_key);
  if (!weak.Alive()) return;
  if (!saved)
    return FailProviderAction(saved.error(), ProviderOverlayMode::kActions);
  ProbeSavedProvider(name, "Saved key for " + name + "; probing /models...",
                     "Saved key for " + name + " \u00b7 ",
                     "Saved key for " + name + ", but /models probe failed: ",
                     announce_auto_model);
}

void TuiController::CancelActiveOAuthSession() noexcept {
  if (auto session = std::move(active_oauth_session_)) {
    session->Cancel();
  }
}

void TuiController::ProviderOAuthStart(const std::string& name,
                                       bool device_code) {
  CancelActiveOAuthSession();
  active_provider_op_.Cancel();
  const bool announce_auto_model =
      base_.model.empty() || HasZeroReadyProviders();
  active_oauth_session_ = std::make_unique<pike::ai::OAuthLoginSession>(
      channel_.Loop(), channel_.Http());
  pike::ai::OAuthLoginOptions opts{.device_code = device_code};
  const auto weak = lifetime_.Weak();
  pike::ai::OAuthLoginCallbacks callbacks{
      .on_authorize_url =
          [weak](std::string_view authorize_url,
                 std::string_view redirect_uri) {
            auto* self = weak.Get();
            if (!self || self->exit_requested_) return;
            self->overlays_.SetProviderOAuthAuthorizeUrl(
                std::string{authorize_url}, std::string{redirect_uri});
            self->Render();
          },
      .on_device_code =
          [weak](std::string_view verification_uri,
                 std::string_view user_code) {
            auto* self = weak.Get();
            if (!self || self->exit_requested_) return;
            self->overlays_.SetProviderOAuthDeviceCode(
                std::string{verification_uri}, std::string{user_code});
            self->Render();
          },
      .on_status =
          [weak](std::string_view status) {
            auto* self = weak.Get();
            if (!self || self->exit_requested_) return;
            const bool exchanging =
                status.find("Exchanging") != std::string_view::npos;
            self->overlays_.SetProviderOAuthStatus(std::string{status},
                                                   exchanging);
            self->Render();
          },
      .on_complete =
          [weak, name, device_code,
           announce_auto_model](pike::Result<pike::ai::OAuthLoginOutcome> res) {
            auto* self = weak.Get();
            if (!self || self->exit_requested_) return;
            auto finished = std::move(self->active_oauth_session_);
            if (!res.has_value()) {
              self->SetPersistentStatus(ResultMessage(res.error()));
              self->overlays_.FailProviderOAuth(res.error().message);
              self->Render();
              return;
            }
            const pike::Result<pike::ai::LoginProviderResult> saved =
                res->oauth.has_value()
                    ? self->channel_.Models().Providers().LoginOAuth(
                          name, *res->oauth)
                    : self->channel_.Models().Providers().Login(name,
                                                                res->api_key);
            if (!weak.Alive()) return;
            if (!saved.has_value()) {
              self->SetPersistentStatus(ResultMessage(saved.error()));
              self->overlays_.FailProviderOAuth(saved.error().message);
              self->Render();
              return;
            }
            if (device_code && name == "openai") {
              self->provider_unreachable_reasons_.erase(name);
              self->provider_probe_notes_[name] = "Codex device flow";
              self->FinishProviderOverlayUpdate(
                  "Signed in to " + name + " \u00b7 Codex device flow",
                  ThemeToken::kSuccess);
              return;
            }
            self->ProbeSavedProvider(
                name, "Signed in to " + name + "; probing /models...",
                "Signed in to " + name + " \u00b7 ",
                "Signed in to " + name + ", but /models probe failed: ",
                announce_auto_model);
          },
  };
  active_oauth_session_->Start(name, std::move(opts), std::move(callbacks));
}

void TuiController::ProviderOAuthSubmitManual(std::string_view input) {
  if (!active_oauth_session_ || !active_oauth_session_->Active()) {
    overlays_.FailProviderOAuth("No active OAuth sign-in session");
    Render();
    return;
  }
  const pike::Status st = active_oauth_session_->SubmitManualInput(input);
  if (!st.has_value()) {
    overlays_.SetProviderError(st.error().message);
    Render();
    return;
  }
  overlays_.ClearProviderOAuthManualInput();
  Render();
}

void TuiController::ProviderOAuthCancel() {
  CancelActiveOAuthSession();
  Render();
}

void TuiController::ProviderLogout(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Logout(name);
  if (!weak.Alive()) return;
  if (!removed)
    return FailProviderAction(removed.error(), ProviderOverlayMode::kActions);
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  FinishProviderOverlayUpdate(
      *removed ? ("Logged out " + name + " (env vars & config.json unchanged)")
               : ("No stored credentials for " + name +
                  " (env vars & config.json unchanged)"),
      ThemeToken::kSuccess);
}

void TuiController::ProviderRemove(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Remove(name);
  if (!weak.Alive()) return;
  if (!removed)
    return FailProviderAction(removed.error(), ProviderOverlayMode::kActions);
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  FinishProviderOverlayUpdate(removed->is_preset
                                  ? ("Reset custom override for preset " + name)
                                  : ("Removed provider " + name),
                              ThemeToken::kSuccess);
}

void TuiController::ProviderTest(const std::string& name) {
  ProbeSavedProvider(name, "Testing " + name + " /models...",
                     "Tested " + name + " \u00b7 ", name + " unreachable: ");
}

void TuiController::ProviderAdd(const ProviderAddDraft& draft) {
  const bool announce_auto_model =
      base_.model.empty() || HasZeroReadyProviders();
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
      if (!saved)
        return FailProviderAction(saved.error(), ProviderOverlayMode::kList);
      provider_unreachable_reasons_.erase(draft.name);
      provider_probe_notes_.erase(draft.name);
      return FinishProviderOverlayUpdate("Saved '" + draft.name + "'; export " +
                                             draft.api_key_env + " to activate",
                                         ThemeToken::kSuccess);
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
      [weak, draft, make_add_req, announce_auto_model](
          TuiController& self,
          pike::Result<pike::ai::ProviderProbeResult> res) {
        if (!res || !res->ok) {
          const std::string err = ExtractProbeFailure(res);
          self.SetPersistentStatus("Probe failed for " + draft.name + ": " +
                                   err);
          self.overlays_.SetProviderError("Probe failed: " + err,
                                          ProviderOverlayMode::kAddUrl);
          return self.Render();
        }
        const auto saved =
            self.channel_.Models().Providers().Add(make_add_req(draft));
        auto* alive = weak.Get();
        if (!alive) return;
        if (!saved)
          return alive->FailProviderAction(saved.error(),
                                           ProviderOverlayMode::kList);
        alive->provider_unreachable_reasons_.erase(draft.name);
        alive->provider_probe_notes_[draft.name] = FormatProbeSummary(*res);
        const std::string& active = !alive->base_.model.empty()
                                        ? alive->base_.model
                                        : alive->channel_.Snapshot().model;
        const std::string auto_note = (announce_auto_model && !active.empty())
                                          ? (" \u00b7 selected " + active)
                                          : "";
        alive->FinishProviderOverlayUpdate("Added " + draft.name + " \u00b7 " +
                                               FormatProbeSummary(*res) +
                                               auto_note,
                                           ThemeToken::kSuccess);
      });
}

void TuiController::ProviderReload() {
  if (channel_.Models().Inference().IsMock()) {
    return FinishProviderOverlayUpdate("Reloaded providers and catalog",
                                       ThemeToken::kSuccess);
  }
  overlays_.SetProviderProbing("Reloading providers and catalog...");
  Render();
  TuiCommandOps::StartSlotTask(
      *this, active_provider_op_,
      [this](pike::CancelToken token) {
        return channel_.Models().Providers().Reload(
            {.refresh_catalog = true, .force_refresh = true}, std::move(token));
      },
      [](TuiController& self, pike::Result<pike::ai::ReloadReport> res) {
        if (!res) {
          self.FinishProviderOverlayUpdate(
              "Reload failed: " + res.error().message, ThemeToken::kError);
        } else {
          self.FinishProviderOverlayUpdate("Reloaded providers and catalog",
                                           ThemeToken::kSuccess);
        }
      });
}

}  // namespace pike::tui::detail
