#include "OverlayController.hpp"

#include "PromptEditor.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

struct ProtocolChoice {
  pike::ai::ProviderProtocol protocol;
  std::string_view name;
  std::string_view description;
};

constexpr std::array<ProtocolChoice, 4> kProtocolChoices = {{
    {pike::ai::ProviderProtocol::kOpenAiChatCompletions,
     "openai_chat_completions", "OpenAI-compatible (/chat/completions)"},
    {pike::ai::ProviderProtocol::kAnthropicMessages, "anthropic_messages",
     "Anthropic Messages (/messages)"},
    {pike::ai::ProviderProtocol::kOpenAiResponses, "openai_responses",
     "OpenAI Responses (/responses)"},
    {pike::ai::ProviderProtocol::kGeminiGenerateContent,
     "gemini_generate_content", "Gemini GenerateContent (/models)"},
}};

struct AuthModeChoice {
  pike::frontend::ProviderAuthMode mode;
  std::string_view label;
  std::string_view description;
};

constexpr std::array<AuthModeChoice, 3> kAuthModeChoices = {{
    {pike::frontend::ProviderAuthMode::kStoredKey, "Saved API key (masked)",
     "Stored in mode-0600 provider-credentials.json"},
    {pike::frontend::ProviderAuthMode::kEnvVar, "Environment variable",
     "Read key from api_key_env at runtime"},
    {pike::frontend::ProviderAuthMode::kNoAuth, "Loopback no-auth",
     "Unauthenticated localhost / 127.0.0.1 / [::1]"},
}};

void WipeString(std::string& secret) noexcept {
  for (char& ch : secret) {
    ch = '\0';
  }
  secret.clear();
}

std::string MaskSecretForDisplay(std::string_view secret) {
  std::size_t codepoints = 0;
  for (std::size_t i = 0; i < secret.size();) {
    const std::size_t next = NextCodepoint(secret, i);
    if (next <= i) {
      break;
    }
    i = next;
    ++codepoints;
  }
  std::string out;
  out.reserve(codepoints * 3);
  for (std::size_t i = 0; i < codepoints; ++i) {
    out += "•";
  }
  return out;
}

bool ApplySingleLineInputKey(const InputEvent& event, std::string& buffer) {
  if (event.key == Key::kBackspace) {
    if (buffer.empty()) {
      return false;
    }
    buffer.resize(PreviousCodepoint(buffer, buffer.size()));
    return true;
  }
  if (event.key == Key::kText && !event.ctrl && !event.alt &&
      !event.text.empty()) {
    bool changed = false;
    for (const char ch : event.text) {
      if (ch == '\r' || ch == '\n') {
        continue;
      }
      buffer.push_back(ch);
      changed = true;
    }
    return changed;
  }
  return false;
}

std::size_t ProtocolIndex(pike::ai::ProviderProtocol proto) noexcept {
  for (std::size_t i = 0; i < kProtocolChoices.size(); ++i) {
    if (kProtocolChoices[i].protocol == proto) {
      return i;
    }
  }
  return 0;
}

std::size_t AuthModeIndex(pike::frontend::ProviderAuthMode mode) noexcept {
  for (std::size_t i = 0; i < kAuthModeChoices.size(); ++i) {
    if (kAuthModeChoices[i].mode == mode) {
      return i;
    }
  }
  return 0;
}

const ProviderOverlayEntry* FindEntryByName(
    const std::vector<ProviderOverlayEntry>& entries, std::string_view name) {
  for (const ProviderOverlayEntry& entry : entries) {
    if (!entry.is_add_custom && entry.status.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

std::vector<ProviderOverlayAction> BuildActionsForEntry(
    const ProviderOverlayEntry& entry) {
  std::vector<ProviderOverlayAction> actions;
  actions.push_back(ProviderOverlayAction{
      .kind = ProviderActionKind::kSetApiKey,
      .label = entry.has_stored_key ? "Update stored API key"
                                    : "Enter API key (masked)",
      .detail = "Saved to 0600 Provider Credential Store",
  });
  actions.push_back(ProviderOverlayAction{
      .kind = ProviderActionKind::kTestConnection,
      .label = "Test /models connection",
      .detail = "Live probe & refresh Model Catalog",
  });
  if (entry.has_stored_key ||
      entry.status.auth_source == pike::ai::ProviderAuthSource::kStored) {
    actions.push_back(ProviderOverlayAction{
        .kind = ProviderActionKind::kLogoutKey,
        .label = "Remove stored API key (logout)",
        .detail = "Delete saved key from 0600 credential store",
    });
  }
  if (!entry.status.is_preset || entry.status.configured) {
    actions.push_back(ProviderOverlayAction{
        .kind = ProviderActionKind::kRemoveProvider,
        .label = entry.status.is_preset ? "Reset custom preset override"
                                        : "Remove custom provider",
        .detail = "Remove from config.json and credential store",
    });
  }
  return actions;
}

void ClearProviderBanner(ProviderOverlayState& state) noexcept {
  state.status_banner.clear();
  state.status_is_error = false;
  state.status_is_success = false;
}

void SetProviderInlineError(ProviderOverlayState& state, std::string msg,
                            OverlayHost& host) {
  state.status_banner = std::move(msg);
  state.status_is_error = true;
  state.status_is_success = false;
  host.OnRequestRender();
}

void AppendBannerIfPresent(std::vector<std::string>& lines,
                           const ProviderOverlayState& state,
                           const Theme& theme, int inner_w) {
  if (state.status_banner.empty()) {
    return;
  }
  const ThemeToken tok = state.status_is_error
                             ? ThemeToken::kError
                             : (state.status_is_success ? ThemeToken::kSuccess
                                                        : ThemeToken::kMuted);
  lines.push_back(WrapModalRow(
      theme.Fg(tok, "  " + SanitizeUntrustedOneLine(state.status_banner)),
      theme, inner_w));
}

std::string FormatProviderListRow(const ProviderOverlayEntry& entry, bool sel,
                                  const Theme& theme) {
  const std::string cursor =
      sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
  if (entry.is_add_custom) {
    const std::string label = "+ Add custom gateway";
    return cursor + (sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, label))
                         : theme.Fg(ThemeToken::kAccent, label));
  }
  const std::string safe_name = SanitizeUntrustedOneLine(entry.status.name);
  if (entry.status.ready) {
    const std::string name_str =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, safe_name))
            : theme.Fg(ThemeToken::kText, safe_name);
    std::string state_part;
    if (entry.unreachable) {
      state_part = "  " + theme.Fg(ThemeToken::kError, "unreachable");
      if (!entry.probe_note.empty()) {
        state_part +=
            " " +
            theme.Fg(ThemeToken::kMuted,
                     "(" + SanitizeUntrustedOneLine(entry.probe_note) + ")");
      }
    } else {
      const std::string model_label =
          std::to_string(entry.status.model_count) +
          (entry.status.model_count == 1 ? " model" : " models");
      state_part =
          "  " + theme.Fg(ThemeToken::kSuccess, "ready · " + model_label);
    }
    const std::string auth_badge = "  [" +
                                   std::string{pike::ai::ProviderAuthSourceName(
                                       entry.status.auth_source)} +
                                   "]";
    return cursor + name_str + state_part +
           theme.Fg(ThemeToken::kMuted, auth_badge);
  }

  // Dimmed uncredentialed Provider Preset / inactive route.
  const std::string tag = entry.status.is_preset ? " [preset]" : "";
  const std::string reason =
      entry.status.missing_reason.empty()
          ? "not configured"
          : SanitizeUntrustedOneLine(entry.status.missing_reason);
  const std::string name_part =
      sel ? theme.Fg(ThemeToken::kAccent, safe_name + tag)
          : theme.Fg(ThemeToken::kDim, safe_name + tag);
  return cursor + name_part + "  " + theme.Fg(ThemeToken::kDim, reason);
}

void AppendProviderListBody(std::vector<std::string>& lines,
                            const ProviderOverlayState& state,
                            std::size_t& selector_index, const Theme& theme,
                            int inner_w, int avail_body) {
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               "Manage ready providers, presets, and custom gateways"),
      theme, inner_w));
  const int banner_rows = state.status_banner.empty() ? 0 : 1;
  const int raw_list = std::max(1, avail_body - 1 - banner_rows);
  const int count = static_cast<int>(state.entries.size());
  if (count == 0) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  (no providers)"), theme, inner_w));
    AppendBannerIfPresent(lines, state, theme, inner_w);
    return;
  }
  selector_index =
      std::min(selector_index, static_cast<std::size_t>(count - 1));
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, selector_index, list_rows);

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index;
    const std::string row = FormatProviderListRow(
        state.entries[static_cast<std::size_t>(i)], sel, theme);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selector_index, start, end, count, theme,
                               inner_w);
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void AppendProviderActionsBody(std::vector<std::string>& lines,
                               ProviderOverlayState& state, const Theme& theme,
                               int inner_w) {
  if (const auto* entry =
          FindEntryByName(state.entries, state.target_provider)) {
    const std::string proto{
        pike::ai::ProviderProtocolName(entry->status.protocol)};
    const std::string url = SanitizeUntrustedOneLine(entry->status.base_url);
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  Protocol: " + proto +
                                         "  URL: " + (url.empty() ? "—" : url)),
        theme, inner_w));
    std::string status_line;
    if (entry->status.ready) {
      status_line =
          entry->unreachable
              ? "Status: unreachable"
              : ("Status: ready · " +
                 std::to_string(entry->status.model_count) + " model(s) [" +
                 std::string{pike::ai::ProviderAuthSourceName(
                     entry->status.auth_source)} +
                 "]");
    } else {
      status_line = "Status: inactive — " +
                    SanitizeUntrustedOneLine(entry->status.missing_reason);
    }
    lines.push_back(WrapModalRow(
        theme.Fg(entry->unreachable ? ThemeToken::kError : ThemeToken::kDim,
                 "  " + status_line),
        theme, inner_w));
  }
  lines.push_back(WrapModalRow("", theme, inner_w));
  if (!state.actions.empty()) {
    state.sub_index = std::min(state.sub_index, state.actions.size() - 1);
  }
  for (std::size_t i = 0; i < state.actions.size(); ++i) {
    const bool sel = i == state.sub_index;
    const ProviderOverlayAction& act = state.actions[i];
    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, act.label))
            : theme.Fg(ThemeToken::kText, act.label);
    const std::string row =
        cursor + label + "  " + theme.Fg(ThemeToken::kMuted, act.detail);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void AppendProviderProtocolBody(std::vector<std::string>& lines,
                                ProviderOverlayState& state, const Theme& theme,
                                int inner_w) {
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               "  Select wire protocol for '" +
                   SanitizeUntrustedOneLine(state.draft.name) + "':"),
      theme, inner_w));
  state.sub_index = std::min(state.sub_index, kProtocolChoices.size() - 1);
  for (std::size_t i = 0; i < kProtocolChoices.size(); ++i) {
    const bool sel = i == state.sub_index;
    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string name{kProtocolChoices[i].name};
    const std::string desc{kProtocolChoices[i].description};
    const std::string label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, name))
            : theme.Fg(ThemeToken::kText, name);
    const std::string row =
        cursor + label + "  " + theme.Fg(ThemeToken::kMuted, desc);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void AppendProviderAuthModeBody(std::vector<std::string>& lines,
                                ProviderOverlayState& state, const Theme& theme,
                                int inner_w) {
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               "  Select authentication mode for '" +
                   SanitizeUntrustedOneLine(state.draft.name) + "':"),
      theme, inner_w));
  state.sub_index = std::min(state.sub_index, kAuthModeChoices.size() - 1);
  for (std::size_t i = 0; i < kAuthModeChoices.size(); ++i) {
    const bool sel = i == state.sub_index;
    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string label_txt{kAuthModeChoices[i].label};
    const std::string desc_txt{kAuthModeChoices[i].description};
    const bool disabled =
        kAuthModeChoices[i].mode == pike::frontend::ProviderAuthMode::kNoAuth &&
        !state.draft.is_loopback;
    const std::string styled_label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, label_txt))
            : theme.Fg(disabled ? ThemeToken::kDim : ThemeToken::kText,
                       label_txt);
    const std::string row =
        cursor + styled_label + "  " + theme.Fg(ThemeToken::kMuted, desc_txt);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void AppendProviderTextStepBody(std::vector<std::string>& lines,
                                const ProviderOverlayState& state,
                                std::string_view prompt,
                                std::string_view field_label,
                                std::string_view display_value,
                                const Theme& theme, int inner_w) {
  lines.push_back(
      WrapModalRow(theme.Fg(ThemeToken::kMuted, prompt), theme, inner_w));
  lines.push_back(WrapModalRow(theme.Fg(ThemeToken::kAccent, field_label) +
                                   theme.Fg(ThemeToken::kText, display_value) +
                                   theme.Fg(ThemeToken::kAccent, "_"),
                               theme, inner_w));
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void AppendProviderConfirmHttpBody(std::vector<std::string>& lines,
                                   const ProviderOverlayState& state,
                                   const Theme& theme, int inner_w) {
  lines.push_back(WrapModalRow(
      theme.Bold(theme.Fg(ThemeToken::kWarning,
                          "  Warning: non-loopback plaintext http://")),
      theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kText,
               "  Endpoint: " + SanitizeUntrustedOneLine(state.draft.base_url)),
      theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               "  Requests and credentials will be sent unencrypted over the "
               "network."),
      theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kWarning,
               "  Press Enter or y to allow insecure http://, or Esc / n to "
               "edit URL."),
      theme, inner_w));
  AppendBannerIfPresent(lines, state, theme, inner_w);
}

void HandleProviderListKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           ProviderOverlayState& state,
                           std::size_t& selector_index, OverlayHost& host) {
  if (HandleOverlayListNavKey(event, keybindings, selector_index,
                              state.entries.size())) {
    host.OnRequestRender();
    return;
  }
  if (event.key == Key::kText && !event.ctrl && !event.alt) {
    if (event.text == "r") {
      host.OnProviderReload();
      return;
    }
    if (event.text == "t" && selector_index < state.entries.size() &&
        !state.entries[selector_index].is_add_custom) {
      host.OnProviderTest(state.entries[selector_index].status.name);
      return;
    }
  }
  if (keybindings.Matches(event, "tui.select.confirm") &&
      selector_index < state.entries.size()) {
    ClearProviderBanner(state);
    const ProviderOverlayEntry& entry = state.entries[selector_index];
    if (entry.is_add_custom) {
      WipeString(state.secret_buffer);
      WipeString(state.draft.api_key);
      state.draft = {};
      state.input_buffer.clear();
      state.mode = ProviderOverlayMode::kAddName;
    } else {
      state.target_provider = entry.status.name;
      state.actions = BuildActionsForEntry(entry);
      state.sub_index = 0;
      state.mode = ProviderOverlayMode::kActions;
    }
    host.OnRequestRender();
  }
}

void HandleProviderActionsKey(const InputEvent& event,
                              const KeybindingsManager& keybindings,
                              ProviderOverlayState& state, OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    ClearProviderBanner(state);
    state.mode = ProviderOverlayMode::kList;
    host.OnRequestRender();
    return;
  }
  if (HandleOverlayListNavKey(event, keybindings, state.sub_index,
                              state.actions.size())) {
    host.OnRequestRender();
    return;
  }
  if (!keybindings.Matches(event, "tui.select.confirm") ||
      state.sub_index >= state.actions.size()) {
    return;
  }
  ClearProviderBanner(state);
  const ProviderActionKind act = state.actions[state.sub_index].kind;
  const std::string target = state.target_provider;
  switch (act) {
    case ProviderActionKind::kSetApiKey:
      WipeString(state.secret_buffer);
      state.mode = ProviderOverlayMode::kApiKeyInput;
      host.OnRequestRender();
      return;
    case ProviderActionKind::kTestConnection:
      host.OnProviderTest(target);
      return;
    case ProviderActionKind::kLogoutKey:
      host.OnProviderLogout(target);
      return;
    case ProviderActionKind::kRemoveProvider:
      host.OnProviderRemove(target);
      return;
  }
}

void HandleProviderApiKeyInputKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  ProviderOverlayState& state,
                                  OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    WipeString(state.secret_buffer);
    ClearProviderBanner(state);
    state.mode = ProviderOverlayMode::kActions;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string trimmed{TrimAsciiView(state.secret_buffer)};
    if (trimmed.empty()) {
      SetProviderInlineError(state, "API key must not be empty", host);
      return;
    }
    const std::string target = state.target_provider;
    WipeString(state.secret_buffer);
    ClearProviderBanner(state);
    host.OnProviderLogin(target, trimmed);
    return;
  }
  if (ApplySingleLineInputKey(event, state.secret_buffer)) {
    ClearProviderBanner(state);
    host.OnRequestRender();
  }
}

void HandleProviderAddNameKey(const InputEvent& event,
                              const KeybindingsManager& keybindings,
                              ProviderOverlayState& state, OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    ClearProviderBanner(state);
    state.input_buffer.clear();
    state.mode = ProviderOverlayMode::kList;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string name{TrimAsciiView(state.input_buffer)};
    if (const auto st =
            pike::frontend::ProviderManager::ValidateProviderName(name);
        !st.has_value()) {
      SetProviderInlineError(state, st.error().message, host);
      return;
    }
    state.draft.name = name;
    state.input_buffer = state.draft.base_url;
    ClearProviderBanner(state);
    state.mode = ProviderOverlayMode::kAddUrl;
    host.OnRequestRender();
    return;
  }
  if (ApplySingleLineInputKey(event, state.input_buffer)) {
    ClearProviderBanner(state);
    host.OnRequestRender();
  }
}

void HandleProviderAddUrlKey(const InputEvent& event,
                             const KeybindingsManager& keybindings,
                             ProviderOverlayState& state, OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    ClearProviderBanner(state);
    state.input_buffer = state.draft.name;
    state.mode = ProviderOverlayMode::kAddName;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string raw_url{TrimAsciiView(state.input_buffer)};
    const auto strict_check =
        pike::frontend::ProviderManager::ValidateAndNormalizeUrl(
            raw_url, /*allow_insecure_http=*/false);
    if (strict_check.has_value()) {
      state.draft.base_url = strict_check->normalized_url;
      state.draft.is_loopback = strict_check->is_loopback;
      state.draft.needs_http_confirm = false;
      state.draft.allow_insecure_http = false;
    } else {
      const auto relaxed_check =
          pike::frontend::ProviderManager::ValidateAndNormalizeUrl(
              raw_url, /*allow_insecure_http=*/true);
      if (!relaxed_check.has_value() || !relaxed_check->is_insecure_http) {
        SetProviderInlineError(state, strict_check.error().message, host);
        return;
      }
      state.draft.base_url = relaxed_check->normalized_url;
      state.draft.is_loopback = false;
      state.draft.needs_http_confirm = true;
      state.draft.allow_insecure_http = false;
    }
    state.draft.protocol =
        pike::frontend::ProviderManager::InferDefaultProtocol(
            state.draft.name, state.draft.base_url);
    state.sub_index = ProtocolIndex(state.draft.protocol);
    ClearProviderBanner(state);
    state.mode = ProviderOverlayMode::kAddProtocol;
    host.OnRequestRender();
    return;
  }
  if (ApplySingleLineInputKey(event, state.input_buffer)) {
    ClearProviderBanner(state);
    host.OnRequestRender();
  }
}

void HandleProviderAddProtocolKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  ProviderOverlayState& state,
                                  OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    ClearProviderBanner(state);
    state.input_buffer = state.draft.base_url;
    state.mode = ProviderOverlayMode::kAddUrl;
    host.OnRequestRender();
    return;
  }
  if (HandleOverlayListNavKey(event, keybindings, state.sub_index,
                              kProtocolChoices.size())) {
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    state.draft.protocol =
        kProtocolChoices[std::min(state.sub_index, kProtocolChoices.size() - 1)]
            .protocol;
    state.sub_index = AuthModeIndex(state.draft.auth_mode);
    ClearProviderBanner(state);
    state.mode = ProviderOverlayMode::kAddAuthMode;
    host.OnRequestRender();
  }
}

void HandleProviderAddAuthModeKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  ProviderOverlayState& state,
                                  OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    ClearProviderBanner(state);
    state.sub_index = ProtocolIndex(state.draft.protocol);
    state.mode = ProviderOverlayMode::kAddProtocol;
    host.OnRequestRender();
    return;
  }
  if (HandleOverlayListNavKey(event, keybindings, state.sub_index,
                              kAuthModeChoices.size())) {
    ClearProviderBanner(state);
    host.OnRequestRender();
    return;
  }
  if (!keybindings.Matches(event, "tui.select.confirm")) {
    return;
  }
  const auto chosen =
      kAuthModeChoices[std::min(state.sub_index, kAuthModeChoices.size() - 1)]
          .mode;
  if (chosen == pike::frontend::ProviderAuthMode::kNoAuth &&
      !state.draft.is_loopback) {
    SetProviderInlineError(
        state,
        "Loopback no-auth is only supported for localhost, 127.0.0.1, or [::1]",
        host);
    return;
  }
  state.draft.auth_mode = chosen;
  ClearProviderBanner(state);
  if (chosen == pike::frontend::ProviderAuthMode::kStoredKey) {
    WipeString(state.secret_buffer);
    state.mode = ProviderOverlayMode::kAddAuthValue;
    host.OnRequestRender();
    return;
  }
  if (chosen == pike::frontend::ProviderAuthMode::kEnvVar) {
    state.input_buffer = state.draft.api_key_env;
    state.mode = ProviderOverlayMode::kAddAuthValue;
    host.OnRequestRender();
    return;
  }
  WipeString(state.secret_buffer);
  WipeString(state.draft.api_key);
  state.draft.api_key_env.clear();
  const ProviderAddDraft submit_draft = state.draft;
  host.OnProviderAdd(submit_draft);
}

void HandleProviderAddAuthValueKey(const InputEvent& event,
                                   const KeybindingsManager& keybindings,
                                   ProviderOverlayState& state,
                                   OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    WipeString(state.secret_buffer);
    ClearProviderBanner(state);
    state.sub_index = AuthModeIndex(state.draft.auth_mode);
    state.mode = ProviderOverlayMode::kAddAuthMode;
    host.OnRequestRender();
    return;
  }
  if (state.draft.auth_mode == pike::frontend::ProviderAuthMode::kStoredKey) {
    if (keybindings.Matches(event, "tui.select.confirm")) {
      const std::string key{TrimAsciiView(state.secret_buffer)};
      if (key.empty()) {
        SetProviderInlineError(state, "API key must not be empty", host);
        return;
      }
      state.draft.api_key = key;
      state.draft.api_key_env.clear();
      WipeString(state.secret_buffer);
      ClearProviderBanner(state);
      if (state.draft.needs_http_confirm) {
        state.mode = ProviderOverlayMode::kAddConfirmHttp;
        host.OnRequestRender();
        return;
      }
      const ProviderAddDraft submit_draft = state.draft;
      WipeString(state.draft.api_key);
      host.OnProviderAdd(submit_draft);
      return;
    }
    if (ApplySingleLineInputKey(event, state.secret_buffer)) {
      ClearProviderBanner(state);
      host.OnRequestRender();
    }
    return;
  }

  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string env_var{TrimAsciiView(state.input_buffer)};
    if (const auto st =
            pike::frontend::ProviderManager::ValidateEnvVarName(env_var);
        !st.has_value()) {
      SetProviderInlineError(state, st.error().message, host);
      return;
    }
    state.draft.api_key_env = env_var;
    WipeString(state.draft.api_key);
    ClearProviderBanner(state);
    if (state.draft.needs_http_confirm) {
      state.mode = ProviderOverlayMode::kAddConfirmHttp;
      host.OnRequestRender();
      return;
    }
    const ProviderAddDraft submit_draft = state.draft;
    host.OnProviderAdd(submit_draft);
    return;
  }
  if (ApplySingleLineInputKey(event, state.input_buffer)) {
    ClearProviderBanner(state);
    host.OnRequestRender();
  }
}

void HandleProviderConfirmHttpKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  ProviderOverlayState& state,
                                  OverlayHost& host) {
  const bool is_plain_text =
      event.key == Key::kText && !event.ctrl && !event.alt;
  const bool decline =
      keybindings.Matches(event, "tui.select.cancel") ||
      (is_plain_text && (event.text == "n" || event.text == "N"));
  if (decline) {
    WipeString(state.draft.api_key);
    ClearProviderBanner(state);
    state.input_buffer = state.draft.base_url;
    state.mode = ProviderOverlayMode::kAddUrl;
    host.OnRequestRender();
    return;
  }
  const bool confirm =
      keybindings.Matches(event, "tui.select.confirm") ||
      (is_plain_text && (event.text == "y" || event.text == "Y"));
  if (confirm) {
    state.draft.allow_insecure_http = true;
    const ProviderAddDraft submit_draft = state.draft;
    WipeString(state.draft.api_key);
    ClearProviderBanner(state);
    host.OnProviderAdd(submit_draft);
  }
}

}  // namespace

void OverlayController::ResetProviderState() {
  WipeString(provider_.secret_buffer);
  WipeString(provider_.draft.api_key);
  provider_ = {};
}

void OverlayController::OpenProviderOverlay(
    std::vector<ProviderOverlayEntry> entries, std::string status_banner,
    bool status_is_error, bool status_is_success,
    std::string initial_login_provider) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kProvider;
  filter_.clear();
  selector_index_ = 0;
  provider_.mode = ProviderOverlayMode::kList;
  provider_.entries = std::move(entries);
  provider_.status_banner = std::move(status_banner);
  provider_.status_is_error = status_is_error;
  provider_.status_is_success = status_is_success;
  if (!initial_login_provider.empty()) {
    bool found = false;
    for (std::size_t i = 0; i < provider_.entries.size(); ++i) {
      if (!provider_.entries[i].is_add_custom &&
          provider_.entries[i].status.name == initial_login_provider) {
        selector_index_ = i;
        provider_.mode = ProviderOverlayMode::kApiKeyInput;
        found = true;
        break;
      }
    }
    if (!found) {
      provider_.status_banner = "Unknown provider: " + initial_login_provider;
      provider_.status_is_error = true;
      provider_.status_is_success = false;
    }
  }
}

void OverlayController::RefreshProviderOverlay(
    std::vector<ProviderOverlayEntry> entries, std::string status_banner,
    bool status_is_error, bool status_is_success, bool return_to_list) {
  if (kind_ != OverlayKind::kProvider) {
    return;
  }
  std::string prev_name;
  bool prev_was_add = false;
  if (selector_index_ < provider_.entries.size()) {
    prev_was_add = provider_.entries[selector_index_].is_add_custom;
    prev_name = provider_.entries[selector_index_].status.name;
  }

  provider_.entries = std::move(entries);
  if (!status_banner.empty()) {
    provider_.status_banner = std::move(status_banner);
    provider_.status_is_error = status_is_error;
    provider_.status_is_success = status_is_success;
  }
  if (return_to_list) {
    WipeString(provider_.secret_buffer);
    WipeString(provider_.draft.api_key);
    provider_.input_buffer.clear();
    provider_.probing_message.clear();
    provider_.mode = ProviderOverlayMode::kList;
  } else if (provider_.mode == ProviderOverlayMode::kActions) {
    if (const auto* entry =
            FindEntryByName(provider_.entries, provider_.target_provider)) {
      provider_.actions = BuildActionsForEntry(*entry);
      provider_.sub_index =
          provider_.actions.empty()
              ? 0
              : std::min(provider_.sub_index, provider_.actions.size() - 1);
    } else {
      provider_.mode = ProviderOverlayMode::kList;
    }
  }

  if (provider_.entries.empty()) {
    selector_index_ = 0;
    return;
  }
  for (std::size_t i = 0; i < provider_.entries.size(); ++i) {
    const auto& entry = provider_.entries[i];
    if ((prev_was_add && entry.is_add_custom) ||
        (!prev_was_add && !entry.is_add_custom &&
         entry.status.name == prev_name)) {
      selector_index_ = i;
      return;
    }
  }
  selector_index_ = std::min(selector_index_, provider_.entries.size() - 1);
}

void OverlayController::SetProviderProbing(std::string message) {
  if (kind_ != OverlayKind::kProvider) {
    return;
  }
  provider_.mode = ProviderOverlayMode::kProbing;
  provider_.probing_message = std::move(message);
  ClearProviderBanner(provider_);
}

void OverlayController::SetProviderError(
    std::string error_message,
    std::optional<ProviderOverlayMode> fallback_mode) {
  if (kind_ != OverlayKind::kProvider) {
    return;
  }
  provider_.probing_message.clear();
  provider_.status_banner = std::move(error_message);
  provider_.status_is_error = true;
  provider_.status_is_success = false;
  if (fallback_mode.has_value()) {
    provider_.mode = *fallback_mode;
  }
}

std::string OverlayController::BuildProviderTitle() const {
  switch (provider_.mode) {
    case ProviderOverlayMode::kList:
      return "Providers";
    case ProviderOverlayMode::kActions:
      return "Provider: " + SanitizeUntrustedOneLine(provider_.target_provider);
    case ProviderOverlayMode::kApiKeyInput:
      return "API Key: " + SanitizeUntrustedOneLine(provider_.target_provider);
    case ProviderOverlayMode::kAddName:
      return "Add custom gateway (1/4: Name)";
    case ProviderOverlayMode::kAddUrl:
      return "Add custom gateway (2/4: Base URL)";
    case ProviderOverlayMode::kAddProtocol:
      return "Add custom gateway (3/4: Wire protocol)";
    case ProviderOverlayMode::kAddAuthMode:
      return "Add custom gateway (4/4: Authentication)";
    case ProviderOverlayMode::kAddAuthValue:
      return provider_.draft.auth_mode ==
                     pike::frontend::ProviderAuthMode::kStoredKey
                 ? "Add custom gateway (API key)"
                 : "Add custom gateway (Env variable)";
    case ProviderOverlayMode::kAddConfirmHttp:
      return "Confirm plaintext HTTP endpoint";
    case ProviderOverlayMode::kProbing:
      return "Probing provider...";
  }
  return "Providers";
}

std::string OverlayController::BuildProviderFooter(
    const KeybindingsManager* keybindings) const {
  const std::string confirm =
      FormatOverlayKeyLabel(keybindings, "tui.select.confirm", "enter");
  const std::string cancel =
      FormatOverlayKeyLabel(keybindings, "tui.select.cancel", "esc");
  switch (provider_.mode) {
    case ProviderOverlayMode::kList:
      return confirm + " select · t test · r reload · " + cancel + " close";
    case ProviderOverlayMode::kActions:
      return confirm + " run · " + cancel + " back";
    case ProviderOverlayMode::kApiKeyInput:
      return confirm + " save & probe · " + cancel + " back";
    case ProviderOverlayMode::kAddName:
    case ProviderOverlayMode::kAddUrl:
    case ProviderOverlayMode::kAddProtocol:
    case ProviderOverlayMode::kAddAuthMode:
    case ProviderOverlayMode::kAddAuthValue:
      return confirm + " next · " + cancel + " back";
    case ProviderOverlayMode::kAddConfirmHttp:
      return confirm + "/y confirm insecure http:// · " + cancel + "/n back";
    case ProviderOverlayMode::kProbing:
      return cancel + " close";
  }
  return cancel + " close";
}

void OverlayController::AppendProviderOverlayBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w,
    int max_h) {
  const int avail_body = std::max(1, max_h - 4);
  switch (provider_.mode) {
    case ProviderOverlayMode::kList:
      AppendProviderListBody(lines, provider_, selector_index_, theme, inner_w,
                             avail_body);
      return;
    case ProviderOverlayMode::kActions:
      AppendProviderActionsBody(lines, provider_, theme, inner_w);
      return;
    case ProviderOverlayMode::kApiKeyInput:
      AppendProviderTextStepBody(
          lines, provider_,
          "  Enter API key for " +
              SanitizeUntrustedOneLine(provider_.target_provider) +
              " (saved to mode-0600 credential store):",
          "  API key: ", MaskSecretForDisplay(provider_.secret_buffer), theme,
          inner_w);
      return;
    case ProviderOverlayMode::kAddName:
      AppendProviderTextStepBody(
          lines, provider_,
          "  Choose a short provider name (letters, digits, '-', '_', '.'):",
          "  Name: ", SanitizeUntrustedOneLine(provider_.input_buffer), theme,
          inner_w);
      return;
    case ProviderOverlayMode::kAddUrl:
      AppendProviderTextStepBody(
          lines, provider_,
          "  Base URL for '" + SanitizeUntrustedOneLine(provider_.draft.name) +
              "' (e.g. https://gateway.example.com/v1 or "
              "http://127.0.0.1:4000/v1):",
          "  Base URL: ", SanitizeUntrustedOneLine(provider_.input_buffer),
          theme, inner_w);
      return;
    case ProviderOverlayMode::kAddProtocol:
      AppendProviderProtocolBody(lines, provider_, theme, inner_w);
      return;
    case ProviderOverlayMode::kAddAuthMode:
      AppendProviderAuthModeBody(lines, provider_, theme, inner_w);
      return;
    case ProviderOverlayMode::kAddAuthValue:
      if (provider_.draft.auth_mode ==
          pike::frontend::ProviderAuthMode::kStoredKey) {
        AppendProviderTextStepBody(
            lines, provider_,
            "  Enter API key for '" +
                SanitizeUntrustedOneLine(provider_.draft.name) +
                "' (saved to mode-0600 credential store):",
            "  API key: ", MaskSecretForDisplay(provider_.secret_buffer), theme,
            inner_w);
      } else {
        AppendProviderTextStepBody(
            lines, provider_,
            "  Enter environment variable name (e.g. MY_GATEWAY_KEY):",
            "  Env var: ", SanitizeUntrustedOneLine(provider_.input_buffer),
            theme, inner_w);
      }
      return;
    case ProviderOverlayMode::kAddConfirmHttp:
      AppendProviderConfirmHttpBody(lines, provider_, theme, inner_w);
      return;
    case ProviderOverlayMode::kProbing: {
      const std::string msg = provider_.probing_message.empty()
                                  ? "Probing /models..."
                                  : provider_.probing_message;
      lines.push_back(WrapModalRow(
          theme.Fg(ThemeToken::kAccent, "  " + SanitizeUntrustedOneLine(msg)),
          theme, inner_w));
      return;
    }
  }
}

void OverlayController::HandleProviderOverlayKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (event.key == Key::kCtrlC) {
    Close();
    host.OnRequestRender();
    return;
  }

  switch (provider_.mode) {
    case ProviderOverlayMode::kProbing:
      if (keybindings.Matches(event, "tui.select.cancel")) {
        Close();
        host.OnRequestRender();
      }
      return;
    case ProviderOverlayMode::kList:
      if (keybindings.Matches(event, "tui.select.cancel")) {
        Close();
        host.OnRequestRender();
        return;
      }
      HandleProviderListKey(event, keybindings, provider_, selector_index_,
                            host);
      return;
    case ProviderOverlayMode::kActions:
      HandleProviderActionsKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kApiKeyInput:
      HandleProviderApiKeyInputKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddName:
      HandleProviderAddNameKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddUrl:
      HandleProviderAddUrlKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddProtocol:
      HandleProviderAddProtocolKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddAuthMode:
      HandleProviderAddAuthModeKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddAuthValue:
      HandleProviderAddAuthValueKey(event, keybindings, provider_, host);
      return;
    case ProviderOverlayMode::kAddConfirmHttp:
      HandleProviderConfirmHttpKey(event, keybindings, provider_, host);
      return;
  }
}

}  // namespace pike::tui::detail
