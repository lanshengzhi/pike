#include "OverlayInternal.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "TranscriptView.hpp"
#include "Unicode.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/OAuthLogin.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/StringUtils.hpp"

#include <string.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

namespace {

std::string ApplySelectedBg(std::string_view fitted, const Theme& theme) {
  const std::string bg = theme.BgSgr(ThemeToken::kSelectedBg);
  if (bg.empty()) return std::string{fitted};
  std::string out = bg;
  out.reserve(bg.size() * 2 + fitted.size() + 8);
  for (std::size_t pos = 0; pos < fitted.size();) {
    const std::size_t reset = fitted.find("\x1b[0m", pos);
    if (reset == std::string_view::npos) {
      out.append(fitted.substr(pos));
      break;
    }
    out.append(fitted.substr(pos, reset - pos));
    out += "\x1b[0m" + bg;
    pos = reset + 4;
  }
  out += "\x1b[0m";
  return out;
}

bool ModelsMatch(const pike::ai::ModelInfo& m, std::string_view provider,
                 std::string_view id) {
  return m.id == id &&
         (provider.empty() || m.provider.empty() || m.provider == provider);
}

void SortModelsByPriority(std::vector<pike::ai::ModelInfo>& models,
                          std::string_view cur_prov, std::string_view cur_id,
                          std::string_view def_prov, std::string_view def_id) {
  std::stable_sort(models.begin(), models.end(),
                   [&](const auto& a, const auto& b) {
                     if (const bool ac = ModelsMatch(a, cur_prov, cur_id),
                         bc = ModelsMatch(b, cur_prov, cur_id);
                         ac != bc) {
                       return ac;
                     }
                     const bool ad = ModelsMatch(a, def_prov, def_id);
                     const bool bd = ModelsMatch(b, def_prov, def_id);
                     return ad != bd ? ad : a.provider < b.provider;
                   });
}

std::string_view ThinkingDesc(pike::ai::ThinkingLevel level) noexcept {
  constexpr std::array<std::string_view, 7> kDesc = {
      "No reasoning",
      "Very brief reasoning (~1k tokens)",
      "Light reasoning (~2k tokens)",
      "Moderate reasoning (~8k tokens)",
      "Deep reasoning (~16k tokens)",
      "Extra-high reasoning (~32k tokens)",
      "Maximum reasoning",
  };
  const auto idx = static_cast<std::size_t>(level);
  return idx < kDesc.size() ? kDesc[idx] : std::string_view{};
}

bool IsWordChar(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return uc >= 0x80 || std::isalnum(uc) != 0 || c == '_';
}

bool EraseLastWord(std::string& buf) {
  if (buf.empty()) return false;
  std::size_t pos = buf.size();
  while (pos > 0) {
    const std::size_t prev = PreviousCodepoint(buf, pos);
    if (pos - prev == 1 && pike::IsAsciiSpace(buf[prev]))
      pos = prev;
    else
      break;
  }
  if (pos > 0) {
    const std::size_t first = PreviousCodepoint(buf, pos);
    const bool word = (pos - first > 1) || IsWordChar(buf[first]);
    pos = first;
    while (pos > 0) {
      const std::size_t prev = PreviousCodepoint(buf, pos);
      if (((pos - prev > 1) || IsWordChar(buf[prev])) != word ||
          (pos - prev == 1 && pike::IsAsciiSpace(buf[prev]))) {
        break;
      }
      pos = prev;
    }
  }
  buf.resize(pos);
  return true;
}

}  // namespace

// ---- Shared Modal Primitives ----------------------------------------------

void WipeSecretString(std::string& secret) noexcept {
  if (!secret.empty()) {
    ::explicit_bzero(secret.data(), secret.size());
  }
  secret.clear();
}

std::size_t StepIndex(std::size_t current, std::size_t count,
                      int delta) noexcept {
  if (count == 0) return 0;
  return delta < 0 ? (current + count - 1) % count : (current + 1) % count;
}

std::size_t PageIndex(std::size_t current, std::size_t count, int direction,
                      int step) noexcept {
  if (count == 0) return 0;
  const int cur = static_cast<int>(std::min(current, count - 1));
  return static_cast<std::size_t>(std::clamp(
      cur + direction * std::max(1, step), 0, static_cast<int>(count - 1)));
}

std::pair<int, int> ComputeWindow(int count, std::size_t selected,
                                  int visible_rows) noexcept {
  if (count <= visible_rows || visible_rows <= 0) return {0, count};
  const int start = std::clamp(static_cast<int>(selected) - visible_rows / 2, 0,
                               count - visible_rows);
  return {start, std::min(count, start + visible_rows)};
}

std::string MakeFullModelId(std::string_view provider, std::string_view id) {
  return provider.empty() ? std::string{id}
                          : (std::string{provider} + "/" + std::string{id});
}

std::string KeyLabel(const KeybindingsManager* kb, std::string_view action,
                     std::string_view fallback) {
  if (kb != nullptr) {
    for (const std::string& k : kb->KeysFor(action)) {
      if (!k.empty()) return k;
    }
  }
  return std::string{fallback};
}

std::string Cursor(bool sel, const Theme& t, std::string_view glyph) {
  return sel ? t.Fg(ThemeToken::kAccent, glyph) : std::string{"  "};
}

std::string Label(bool sel, std::string_view text, const Theme& t, bool dim) {
  return sel ? t.Bold(t.Fg(ThemeToken::kAccent, text))
             : t.Fg(dim ? ThemeToken::kDim : ThemeToken::kText, text);
}

std::string CheckMark(bool on, const Theme& t) {
  return on ? t.Fg(ThemeToken::kAccent, "✓ ") : std::string{"  "};
}

OverlayKeyStep DispatchStandardListKeys(
    FilteredListState& list, const OverlayKeyCtx& ctx, std::size_t count,
    const std::function<void()>& on_filter, bool esc_clears_filter,
    bool handle_ctrl_c, TextInputOptions input_opts) {
  switch (HandleStandardListKeys(list, ctx.event, ctx.key_id, ctx.kb, count,
                                 esc_clears_filter, handle_ctrl_c,
                                 input_opts)) {
    case ListKeyAction::kClose:
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    case ListKeyAction::kFilterChanged:
      if (on_filter) on_filter();
      [[fallthrough]];
    case ListKeyAction::kRedraw:
      return HandledStep(/*needs_render=*/true);
    case ListKeyAction::kUnhandled:
      return HandledStep(/*needs_render=*/false);
  }
  return HandledStep(/*needs_render=*/false);
}

ModalFrame::ModalFrame(const Theme& theme, int screen_w, int screen_h,
                       std::string_view title)
    : theme_(theme),
      box_w_(std::clamp(screen_w - 4, 24, 92)),
      inner_w_(std::max(10, box_w_ - 4)),
      max_h_(std::clamp(screen_h - 4, 6, 24)) {
  lines_.push_back(BorderLine("┌", "┐"));
  Row(theme_.Bold(theme_.Fg(ThemeToken::kAccent, title)));
}

std::string ModalFrame::BorderLine(const char* left, const char* right) const {
  return theme_.Fg(ThemeToken::kBorderAccent,
                   std::string{left} + RepeatRule(box_w_ - 2) + right);
}

void ModalFrame::ItemRow(bool selected, std::string_view content) {
  std::string fitted = PadToWidth(TruncateToWidth(content, inner_w_), inner_w_);
  if (selected) fitted = ApplySelectedBg(fitted, theme_);
  lines_.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                   theme_.Fg(ThemeToken::kBorderAccent, " │"));
}

void ModalFrame::StatusBanner(std::string_view text, ThemeToken color) {
  if (!text.empty()) {
    Row(theme_.Fg(color, "  " + SanitizeUntrustedOneLine(text)));
  }
}

void ModalFrame::InputRow(std::string_view label, std::string_view value,
                          ThemeToken label_color) {
  Row(theme_.Fg(label_color, label) + theme_.Fg(ThemeToken::kText, value) +
      theme_.Fg(ThemeToken::kAccent, "_"));
}

void ModalFrame::WrappedBlock(std::string_view text, int max_lines,
                              ThemeToken color) {
  if (text.empty() || max_lines <= 0) return;
  const auto wrapped = WrapAnsiText(text, std::max(8, inner_w_ - 2));
  const int count = std::min(static_cast<int>(wrapped.size()), max_lines);
  for (int i = 0; i < count; ++i) {
    std::string line = wrapped[static_cast<std::size_t>(i)];
    if (i == count - 1 && static_cast<int>(wrapped.size()) > count) {
      line = TruncateToWidth(line, std::max(4, inner_w_ - 5)) + "...";
    }
    Row("  " + theme_.Fg(color, line));
  }
}

void ModalFrame::Footer(std::string_view text, bool raw_styled, bool wrap) {
  if (!wrap) {
    Row(raw_styled ? text : std::string_view{theme_.Dim(text)});
    return;
  }
  for (const std::string& f : WrapAnsiText(text, inner_w_)) {
    Row(raw_styled ? std::string_view{f} : std::string_view{theme_.Dim(f)});
  }
}

OverlaySpec ModalFrame::Finish() {
  lines_.push_back(BorderLine("└", "┘"));
  return {.lines = std::move(lines_), .width = box_w_, .max_height = max_h_};
}

std::string DisplayTextInput(const TextInputState& input) {
  if (!input.masked) return SanitizeUntrustedOneLine(input.value);
  const std::size_t n = CountCodepoints(input.value);
  std::string out;
  out.reserve(n * 3);
  for (std::size_t i = 0; i < n; ++i) out += "•";
  return out;
}

bool HandleTextInputKey(TextInputState& input, const InputEvent& event,
                        std::string_view key_id, const KeybindingsManager& kb,
                        TextInputOptions opts) {
  auto& value = input.value;
  if (opts.allow_ctrl_u && event.IsCtrl('u')) {
    if (value.empty()) return false;
    value.clear();
    return true;
  }
  if (opts.allow_ctrl_w &&
      (event.IsCtrl('w') ||
       (event.key == Key::kBackspace && (event.alt || event.ctrl)) ||
       kb.MatchesKeyId(key_id, "tui.editor.delete_word_backward"))) {
    return EraseLastWord(value);
  }
  const bool bs = (event.key == Key::kBackspace &&
                   (!opts.allow_ctrl_w || (!event.ctrl && !event.alt))) ||
                  (opts.match_backspace_action &&
                   kb.MatchesKeyId(key_id, "tui.editor.delete_char_backward"));
  if (bs) {
    if (value.empty()) return false;
    value.resize(PreviousCodepoint(value, value.size()));
    return true;
  }
  if (opts.allow_paste && event.key == Key::kPaste) {
    const std::string one = OneLine(event.text);
    if (one.empty()) return false;
    value += one;
    return true;
  }
  if (event.key == Key::kText && !event.ctrl && !event.alt && !event.super &&
      !event.text.empty()) {
    if (!opts.ignore_newlines) {
      value += event.text;
      return true;
    }
    bool changed = false;
    for (const char ch : event.text) {
      if (ch != '\r' && ch != '\n') {
        value.push_back(ch);
        changed = true;
      }
    }
    return changed;
  }
  return false;
}

bool HandleListNavKey(FilteredListState& list, std::string_view key_id,
                      const KeybindingsManager& kb, std::size_t count,
                      int page_step) noexcept {
  if (kb.MatchesKeyId(key_id, "tui.select.up"))
    list.index = StepIndex(list.index, count, -1);
  else if (kb.MatchesKeyId(key_id, "tui.select.down"))
    list.index = StepIndex(list.index, count, 1);
  else if (kb.MatchesKeyId(key_id, "tui.select.page_up"))
    list.index = PageIndex(list.index, count, -1, page_step);
  else if (kb.MatchesKeyId(key_id, "tui.select.page_down"))
    list.index = PageIndex(list.index, count, 1, page_step);
  else
    return false;
  return true;
}

ListKeyAction HandleStandardListKeys(
    FilteredListState& list, const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& kb, std::size_t count, bool esc_clears_filter,
    bool handle_ctrl_c, TextInputOptions input_opts) {
  const bool cancel = kb.MatchesKeyId(key_id, "tui.select.cancel");
  if ((handle_ctrl_c && event.IsCtrl('c')) || (cancel && esc_clears_filter)) {
    if (!list.filter.Empty()) {
      list.filter.Clear();
      list.index = 0;
      return ListKeyAction::kFilterChanged;
    }
    return ListKeyAction::kClose;
  }
  if (cancel) return ListKeyAction::kClose;
  if (HandleListNavKey(list, key_id, kb, count)) return ListKeyAction::kRedraw;
  return HandleTextInputKey(list.filter, event, key_id, kb, input_opts)
             ? ListKeyAction::kFilterChanged
             : ListKeyAction::kUnhandled;
}

void RenderListFilterRow(const FilteredListState& list, ModalFrame& frame,
                         std::string_view placeholder,
                         std::string_view prefix) {
  if (list.filter.Empty()) {
    frame.Row(frame.theme().Fg(ThemeToken::kAccent, prefix) +
              frame.theme().Fg(ThemeToken::kMuted, placeholder));
  } else {
    frame.InputRow(prefix, list.filter.value);
  }
}

namespace {

// ---- Completion, Hotkeys & Simple Selector Overlays -----------------------

OverlayKeyStep HandleOverlayKey(CompletionOverlay& c,
                                const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  if (const bool up = kb.MatchesKeyId(ctx.key_id, "tui.select.up");
      up || kb.MatchesKeyId(ctx.key_id, "tui.select.down")) {
    if (!c.items.empty()) {
      c.index = StepIndex(c.index, c.items.size(), up ? -1 : 1);
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  }
  if (const bool pu = kb.MatchesKeyId(ctx.key_id, "tui.select.page_up");
      pu || kb.MatchesKeyId(ctx.key_id, "tui.select.page_down")) {
    if (!c.items.empty()) {
      const std::size_t next = PageIndex(c.index, c.items.size(), pu ? -1 : 1,
                                         ctx.autocomplete_max_visible);
      if (next != c.index) {
        c.index = next;
        return HandledStep(/*needs_render=*/true);
      }
    }
    return HandledStep();
  }
  if (const bool confirm = kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
      confirm || kb.MatchesKeyId(ctx.key_id, "tui.input.tab")) {
    if (!c.items.empty()) {
      const bool submit =
          confirm && c.request.kind == CompletionRequest::Kind::kSlashCommand;
      return IntentStep(
          AcceptCompletionIntent{
              .request = c.request, .item = c.items[c.index], .submit = submit},
          /*close=*/true);
    }
    if (!confirm) {
      return IntentStep(RefreshCompletionIntent{.allow_exact = true},
                        /*close=*/false, /*needs_render=*/true);
    }
    return HandledStep();
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  return {};
}

OverlaySpec RenderOverlay(HotkeysOverlay& h, const OverlayRenderCtx& ctx) {
  ModalFrame frame(ctx.theme, ctx.screen_w, ctx.screen_h, "Hotkeys");
  const int total = static_cast<int>(h.lines.size()), body = frame.avail_body();
  h.scroll = std::clamp(h.scroll, 0, std::max(0, total - body));
  for (int i = h.scroll; i < std::min(total, h.scroll + body); ++i) {
    frame.Row(h.lines[static_cast<std::size_t>(i)]);
  }
  frame.Footer("up/down scroll, Esc close");
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(HotkeysOverlay& h, const OverlayKeyCtx& ctx) {
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel"))
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.up"))
    h.scroll = std::max(0, h.scroll - 1);
  else if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.down"))
    ++h.scroll;
  else if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.page_up"))
    h.scroll = std::max(0, h.scroll - 10);
  else if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.page_down"))
    h.scroll += 10;
  else
    return HandledStep();
  return HandledStep(/*needs_render=*/true);
}

struct TrustMeta {
  std::string trust_path{};
  std::optional<std::string> parent_path{};
  std::optional<pike::config::ProjectTrustEntry> saved{};
  std::string saved_text{"none"};
};

TrustMeta ResolveTrustMeta(const pike::session::ReadModelBase& base) {
  TrustMeta m;
  if (const auto opts = pike::config::GetProjectTrustOptions(base.cwd, false);
      !opts.empty()) {
    // Bind a local so the guard and the dereference name the same object:
    // clang-tidy-19's bugprone-unchecked-optional-access cannot track optionals
    // through container front() temporaries.
    const auto& saved_path_opt = opts.front().saved_path;
    if (saved_path_opt.has_value()) {
      m.trust_path = *saved_path_opt;
    }
  }
  m.parent_path = pike::config::GetProjectTrustParentPath(base.cwd);
  if (!base.resources.config_dir.empty()) {
    if (auto res =
            pike::config::ProjectTrustStore{base.resources.config_dir}.GetEntry(
                base.cwd);
        !res) {
      m.saved_text =
          "unavailable (" + SanitizeUntrustedOneLine(res.error().message) + ")";
    } else {
      // Bind a local so the guard and the dereference name the same object:
      // clang-tidy-19's bugprone-unchecked-optional-access cannot track
      // nested expected<optional<T>> indirection.
      const auto& res_opt = *res;
      if (res_opt.has_value()) {
        m.saved = res_opt;
        const auto& saved = *res_opt;
        m.saved_text = std::string{saved.decision ? "trusted" : "untrusted"} +
                       (!m.trust_path.empty() && saved.path != m.trust_path
                            ? " (inherited from "
                            : " (") +
                       SanitizeUntrustedOneLine(saved.path) + ")";
      }
    }
  }
  return m;
}

bool IsSavedTrustOption(const SelectorItem& item, const TrustMeta& m) {
  if (!m.saved) return false;
  if (item.value == "parent") {
    return m.saved->decision && m.parent_path &&
           m.saved->path == *m.parent_path;
  }
  if (m.trust_path.empty() || m.saved->path != m.trust_path) return false;
  return (item.value == "trust" && m.saved->decision) ||
         (item.value == "untrust" && !m.saved->decision);
}

OverlaySpec RenderOverlay(SimpleSelectorOverlay& s,
                          const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  const bool is_trust = s.kind == SimpleSelectorKind::kTrust;
  const bool is_missing_cwd = s.kind == SimpleSelectorKind::kMissingSessionCwd;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h,
                   is_trust         ? "Project trust"
                   : is_missing_cwd ? "Session directory not found"
                                    : "Fork from message");
  if (is_trust) {
    const TrustMeta meta = ResolveTrustMeta(ctx.base);
    const bool sp = frame.avail_body() >= static_cast<int>(s.items.size()) + 7;
    frame.Muted(SanitizeUntrustedOneLine(ctx.base.cwd));
    if (sp) frame.Blank();
    frame.Muted("Saved decision: " + meta.saved_text);
    frame.Muted(std::string{"Current session: "} +
                (ctx.base.resources.project_trusted ? "trusted" : "untrusted"));
    if (sp) frame.Blank();
    frame.Row(t.Fg(ThemeToken::kText, "Trust this project?"));
    if (s.items.empty()) {
      frame.Dim("(none)");
    } else {
      RenderListWindowed(s.list, frame, s.items.size(),
                         std::max(1, frame.avail_body() - (sp ? 7 : 4)),
                         [&](std::size_t i, bool sel) {
                           return Cursor(sel, t) +
                                  CheckMark(
                                      IsSavedTrustOption(s.items[i], meta), t) +
                                  Label(sel, s.items[i].label, t);
                         });
    }
    if (sp) frame.Blank();
    frame.Footer(
        t.Fg(ThemeToken::kDim, "↑↓") + t.Fg(ThemeToken::kMuted, " navigate  ") +
            t.Fg(ThemeToken::kDim, "enter") +
            t.Fg(ThemeToken::kMuted, " save  ") +
            t.Fg(ThemeToken::kDim, "esc") + t.Fg(ThemeToken::kMuted, " cancel"),
        /*raw_styled=*/true);
  } else if (is_missing_cwd) {
    int reserved = 0;
    if (!s.prompt.empty()) {
      frame.Row(t.Fg(ThemeToken::kWarning, SanitizeUntrustedOneLine(s.prompt)));
      frame.Blank();
      reserved = 2;
    }
    if (s.items.empty()) {
      frame.Dim("(none)");
    } else {
      RenderListWindowed(
          s.list, frame, s.items.size(),
          std::max(1, frame.avail_body() - reserved),
          [&](std::size_t i, bool sel) {
            return Cursor(sel, t) + Label(sel, s.items[i].label, t) +
                   (s.items[i].detail.empty()
                        ? ""
                        : "  " + t.Fg(ThemeToken::kMuted, s.items[i].detail));
          });
    }
    frame.Footer("↑↓ navigate  Enter select  Esc cancel");
  } else {
    if (s.items.empty()) {
      frame.Dim("(none)");
    } else {
      RenderListWindowed(
          s.list, frame, s.items.size(), frame.avail_body(),
          [&](std::size_t i, bool sel) {
            return Cursor(sel, t) + Label(sel, s.items[i].label, t) +
                   (s.items[i].detail.empty()
                        ? ""
                        : "  " + t.Fg(ThemeToken::kMuted, s.items[i].detail));
          });
    }
    frame.Footer("up/down, PageUp/PageDown, Enter, Esc");
  }
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(SimpleSelectorOverlay& s,
                                const OverlayKeyCtx& ctx) {
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    if (s.kind == SimpleSelectorKind::kMissingSessionCwd) {
      return IntentStep(MissingSessionCwdIntent{.action = "cancel"},
                        /*close=*/true);
    }
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  if (HandleListNavKey(s.list, ctx.key_id, ctx.kb, s.items.size())) {
    return HandledStep(/*needs_render=*/true);
  }
  if ((s.kind == SimpleSelectorKind::kTrust ||
       s.kind == SimpleSelectorKind::kMissingSessionCwd) &&
      !s.items.empty() &&
      (IsPlainText(ctx.event, "k") || IsPlainText(ctx.event, "j"))) {
    s.list.index =
        StepIndex(s.list.index, s.items.size(), ctx.event.text == "k" ? -1 : 1);
    return HandledStep(/*needs_render=*/true);
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    if (s.items.empty()) {
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    }
    std::string val = s.items[std::min(s.list.index, s.items.size() - 1)].value;
    if (s.kind == SimpleSelectorKind::kFork) {
      return IntentStep(ForkSessionIntent{.entry_id = std::move(val)},
                        /*close=*/true);
    }
    if (s.kind == SimpleSelectorKind::kMissingSessionCwd) {
      return IntentStep(MissingSessionCwdIntent{.action = std::move(val)},
                        /*close=*/true);
    }
    return IntentStep(SetProjectTrustIntent{.action = std::move(val)},
                      /*close=*/true);
  }
  return HandledStep();
}

// ---- Settings Overlay -----------------------------------------------------

constexpr const char* kClearOverrideValue = "__clear__";

struct SubmenuOption {
  std::string value{}, label{}, description{};
  bool is_current{false};
};

struct SettingsSubmenuMeta {
  std::string_view title, prompt;
  bool searchable, show_check, preview_theme;
};

constexpr std::array<SettingsSubmenuMeta, 7> kSettingsSubmenuMeta = {{
    {"Settings", "", true, false, false},
    {"Settings › Theme",
     "Select a theme, or choose automatic to follow terminal appearance.", true,
     true, true},
    {"Settings › Automatic Theme",
     "Choose themes for terminal light and dark appearance.", false, false,
     false},
    {"Settings › Light Theme",
     "Select the theme to use for light terminal appearance.", true, true,
     true},
    {"Settings › Dark Theme",
     "Select the theme to use for dark terminal appearance.", true, true, true},
    {"Settings › Per-Model Thinking Level", "Select a model to configure", true,
     false, false},
    {"", "Select default thinking level for this model", false, true, false},
}};

const SettingsSubmenuMeta& SubMeta(SettingsSubmenuKind k) noexcept {
  return kSettingsSubmenuMeta[static_cast<std::size_t>(k)];
}

std::optional<std::pair<std::string, std::string>> ParseAutoTheme(
    std::string_view sel) {
  const std::size_t slash = sel.find('/');
  if (slash == std::string_view::npos) return std::nullopt;
  const auto light = pike::TrimAscii(sel.substr(0, slash));
  const auto dark = pike::TrimAscii(sel.substr(slash + 1));
  if (light.empty() || dark.empty()) return std::nullopt;
  return std::pair{std::string{light}, std::string{dark}};
}

std::string PreferredTheme(const std::vector<std::string>& avail,
                           std::string_view pref, std::string_view fb) {
  auto has = [&](std::string_view n) {
    return !n.empty() &&
           std::find(avail.begin(), avail.end(), n) != avail.end();
  };
  if (has(pref)) return std::string{pref};
  if (has(fb)) return std::string{fb};
  return avail.empty() ? std::string{fb} : avail.front();
}

std::vector<SubmenuOption> ActiveSubmenuOptions(const SettingsOverlay& s) {
  auto filter_opts = [&](std::vector<SubmenuOption> raw) {
    if (s.sub.filter.Empty()) return raw;
    std::vector<SubmenuOption> out;
    for (const std::size_t i :
         FuzzyFilterIndices(raw.size(), s.sub.filter.value, [&](std::size_t j) {
           return raw[j].label + " " + raw[j].description;
         })) {
      out.push_back(std::move(raw[i]));
    }
    return out;
  };
  if (SubMeta(s.submenu).preview_theme) {
    const std::string& active =
        s.submenu == SettingsSubmenuKind::kThemeAutoLightPick  ? s.light_theme
        : s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick ? s.dark_theme
                                                               : s.single_theme;
    std::vector<SubmenuOption> out;
    if (std::find(s.available_themes.begin(), s.available_themes.end(),
                  "system") != s.available_themes.end()) {
      out.push_back({"system", "system",
                     "Theme created from your terminal's colors",
                     active == "system"});
    }
    if (s.submenu == SettingsSubmenuKind::kThemeSingle) {
      out.push_back(
          {"/", "automatic",
           "Use separate themes for light and dark terminal appearance",
           false});
    }
    for (const auto& name : s.available_themes) {
      if (name != "system") out.push_back({name, name, "", active == name});
    }
    return filter_opts(std::move(out));
  }
  if (s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
    return {
        {"light", "Light theme",
         "Theme to use in automatic mode when the terminal is light (" +
             s.light_theme + ")",
         false},
        {"dark", "Dark theme",
         "Theme to use in automatic mode when the terminal is dark (" +
             s.dark_theme + ")",
         false},
        {"apply", "Apply",
         "Save and go back (" + s.light_theme + "/" + s.dark_theme + ")",
         false},
        {"single", "Change mode", "Switch to one theme for light and dark",
         false},
    };
  }
  if (s.submenu == SettingsSubmenuKind::kModelThinkingModel) {
    auto models = s.available_models;
    SortModelsByPriority(models, s.current_provider, s.current_model_id,
                         s.default_provider, s.default_model_id);
    std::vector<SubmenuOption> out;
    for (const auto& m : models) {
      const std::string key = MakeFullModelId(m.provider, m.id);
      const auto it = s.model_thinking_levels.find(key);
      out.push_back({key, m.id + " [" + m.provider + "]",
                     it != s.model_thinking_levels.end() ? it->second : "",
                     ModelsMatch(m, s.current_provider, s.current_model_id)});
    }
    if (out.empty()) {
      out.push_back({"__none__", "No models available",
                     "Configure a provider or API key first", false});
    }
    return filter_opts(std::move(out));
  }
  if (s.submenu == SettingsSubmenuKind::kModelThinkingLevel) {
    const std::string key =
        MakeFullModelId(s.selected_model_provider, s.selected_model_id);
    const auto it = s.model_thinking_levels.find(key);
    const std::string ov =
        it != s.model_thinking_levels.end() ? it->second : std::string{};
    std::vector<SubmenuOption> out;
    for (const auto lvl : s.selected_model_levels) {
      const std::string name{pike::ai::ThinkingLevelName(lvl)};
      out.push_back({name, name, std::string{ThinkingDesc(lvl)}, name == ov});
    }
    if (!ov.empty()) {
      out.push_back(
          {kClearOverrideValue, "(clear override)",
           "Revert to global default (" + s.global_default_thinking + ")",
           false});
    }
    return out;
  }
  return {};
}

std::vector<std::size_t> FilterSettingsItems(
    const std::vector<SettingsItemSpec>& items, std::string_view query) {
  if (query.empty())
    return FuzzyFilterIndices(items.size(), "",
                              [](auto) { return std::string_view{}; });
  std::vector<std::pair<double, std::size_t>> matches;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (const auto m = FuzzyMatch(query, items[i].label + " " + items[i].key);
        m.matches) {
      matches.emplace_back(m.score, i);
    } else if (const auto d = FuzzyMatch(
                   query, items[i].value + " " + items[i].description);
               d.matches) {
      matches.emplace_back(d.score + 50.0, i);
    }
  }
  std::stable_sort(matches.begin(), matches.end(),
                   [](auto a, auto b) { return a.first < b.first; });
  std::vector<std::size_t> out;
  out.reserve(matches.size());
  for (const auto& [_, idx] : matches) out.push_back(idx);
  return out;
}

OverlayKeyStep PreviewSettingsTheme(const SettingsOverlay& s,
                                    const std::vector<SubmenuOption>& opts) {
  if (!SubMeta(s.submenu).preview_theme || opts.empty() ||
      s.sub.index >= opts.size()) {
    return HandledStep(/*needs_render=*/true);
  }
  const std::string& val = opts[s.sub.index].value;
  return IntentStep(
      ThemeIntent{
          .selector = val == "/" ? (s.light_theme + "/" + s.dark_theme) : val,
          .commit = false},
      /*close=*/false, /*needs_render=*/true);
}

OverlayKeyStep EnterAutoThemeMenu(SettingsOverlay& s, std::size_t index) {
  s.sub.filter.Clear();
  s.submenu = SettingsSubmenuKind::kThemeAutomatic;
  s.sub.index = index;
  return IntentStep(ThemeIntent{.selector = s.light_theme + "/" + s.dark_theme,
                                .commit = false},
                    /*close=*/false, /*needs_render=*/true);
}

OverlayKeyStep EnterSettingsSubmenu(SettingsOverlay& s,
                                    SettingsSubmenuKind kind,
                                    std::string_view focus_val) {
  s.sub.filter.Clear();
  s.submenu = kind;
  const auto opts = ActiveSubmenuOptions(s);
  s.sub.index =
      focus_val.empty() ? 0 : FindIndexIf(opts.size(), [&](std::size_t i) {
                                return opts[i].value == focus_val;
                              }).value_or(0);
  return SubMeta(kind).preview_theme ? PreviewSettingsTheme(s, opts)
                                     : HandledStep(/*needs_render=*/true);
}

void ExitSettingsSubmenu(SettingsOverlay& s) {
  s.sub.filter.Clear();
  s.submenu = SettingsSubmenuKind::kNone;
  s.main.index = s.saved_main_index;
}

void RenderSettingsMain(SettingsOverlay& s, ModalFrame& frame, const Theme& t,
                        const std::string& confirm, const std::string& cancel) {
  RenderListFilterRow(s.main, frame, "type to filter settings...");
  const auto vis = FilterSettingsItems(s.items, s.main.filter.value);
  if (vis.empty()) {
    frame.Muted("  No matching settings");
  } else {
    s.main.Clamp(vis.size());
    const auto& active = s.items[vis[s.main.index]];
    const int cap =
        frame.avail_body() >= 8 ? 2 : (frame.avail_body() >= 5 ? 1 : 0);
    const int desc_rows =
        (!active.description.empty() && cap > 0)
            ? std::min(cap, static_cast<int>(
                                WrapAnsiText(active.description,
                                             std::max(8, frame.inner_w() - 2))
                                    .size()))
            : 0;
    const int sp = (desc_rows > 0 && frame.avail_body() >= 7) ? 1 : 0;
    int max_w = 18;
    for (const std::size_t i : vis) {
      max_w = std::max(max_w, VisibleWidth(s.items[i].label));
    }
    const int col =
        std::clamp(max_w + 2, 16, std::max(16, frame.inner_w() - 18));
    RenderListWindowed(
        s.main, frame, vis.size(),
        std::max(1, frame.avail_body() - 1 - sp - desc_rows),
        [&](std::size_t i, bool sel) {
          const auto& item = s.items[vis[i]];
          return Cursor(sel, t) +
                 Label(sel, PadToWidth(TruncateToWidth(item.label, col), col),
                       t) +
                 t.Fg(sel ? ThemeToken::kAccent : ThemeToken::kMuted,
                      SanitizeUntrustedOneLine(item.value));
        });
    if (sp > 0) frame.Blank();
    frame.WrappedBlock(active.description, desc_rows);
  }
  frame.Footer("Type to filter · " + confirm + " change · " + cancel +
               " close");
}

OverlaySpec RenderOverlay(SettingsOverlay& s, const OverlayRenderCtx& ctx) {
  const auto& m = SubMeta(s.submenu);
  const std::string title =
      s.submenu == SettingsSubmenuKind::kModelThinkingLevel
          ? ("Thinking Level for " + s.selected_model_id + " [" +
             s.selected_model_provider + "]")
          : std::string{m.title};
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, title);
  const std::string confirm = KeyLabel(ctx.kb, "tui.select.confirm", "enter");
  const std::string cancel = KeyLabel(ctx.kb, "tui.select.cancel", "esc");
  if (s.submenu == SettingsSubmenuKind::kNone) {
    RenderSettingsMain(s, frame, t, confirm, cancel);
    return frame.Finish();
  }

  int used = 0;
  if (!m.prompt.empty() && frame.avail_body() >= 4) {
    frame.Muted(m.prompt);
    ++used;
  }
  if (m.searchable) {
    RenderListFilterRow(s.sub, frame, "type to filter...");
    ++used;
  }
  const auto opts = ActiveSubmenuOptions(s);
  if (opts.empty()) {
    frame.Muted("  No matching entries");
  } else {
    s.sub.Clamp(opts.size());
    const auto& active = opts[s.sub.index];
    const int desc_rows =
        (!active.description.empty() && frame.avail_body() - used >= 4) ? 1 : 0;
    RenderListWindowed(
        s.sub, frame, opts.size(),
        std::max(1, frame.avail_body() - used - desc_rows),
        [&](std::size_t i, bool sel) {
          const auto& opt = opts[i];
          std::string row = Cursor(sel, t) +
                            (m.show_check ? CheckMark(opt.is_current, t) : "") +
                            Label(sel, opt.label, t);
          if (s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
            const std::string tag = opt.value == "light"  ? s.light_theme
                                    : opt.value == "dark" ? s.dark_theme
                                    : opt.value == "apply"
                                        ? "save and go back"
                                        : "switch to single theme";
            row += "  " + t.Fg(ThemeToken::kMuted, tag);
          } else if (s.submenu == SettingsSubmenuKind::kModelThinkingModel &&
                     !opt.description.empty()) {
            row += "  " + t.Fg(ThemeToken::kMuted, opt.description);
          }
          return row;
        });
    frame.WrappedBlock(active.description, desc_rows);
  }
  frame.Footer(confirm + " select · " + cancel + " back");
  return frame.Finish();
}

OverlayKeyStep ConfirmSettingsSubmenu(SettingsOverlay& s,
                                      const SubmenuOption& chosen) {
  switch (s.submenu) {
    case SettingsSubmenuKind::kThemeSingle:
      if (chosen.value == "/") return EnterAutoThemeMenu(s, 0);
      s.single_theme = chosen.value;
      ExitSettingsSubmenu(s);
      return IntentStep(ThemeIntent{.selector = chosen.value, .commit = true});
    case SettingsSubmenuKind::kThemeAutomatic:
      if (chosen.value == "light" || chosen.value == "dark") {
        const bool dark = chosen.value == "dark";
        return EnterSettingsSubmenu(
            s,
            dark ? SettingsSubmenuKind::kThemeAutoDarkPick
                 : SettingsSubmenuKind::kThemeAutoLightPick,
            dark ? s.dark_theme : s.light_theme);
      }
      if (chosen.value == "apply") {
        ExitSettingsSubmenu(s);
        return IntentStep(ThemeIntent{
            .selector = s.light_theme + "/" + s.dark_theme, .commit = true});
      }
      if (chosen.value == "single") {
        s.single_theme = s.terminal_appearance == ThemeAppearance::kLight
                             ? s.light_theme
                             : s.dark_theme;
        return EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeSingle,
                                    s.single_theme);
      }
      return HandledStep();
    case SettingsSubmenuKind::kThemeAutoLightPick:
    case SettingsSubmenuKind::kThemeAutoDarkPick: {
      const bool dark = s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick;
      (dark ? s.dark_theme : s.light_theme) = chosen.value;
      return EnterAutoThemeMenu(s, dark ? 1 : 0);
    }
    case SettingsSubmenuKind::kModelThinkingModel: {
      if (chosen.value == "__none__") return HandledStep();
      const std::size_t slash = chosen.value.find('/');
      s.selected_model_provider =
          slash == std::string::npos ? "" : chosen.value.substr(0, slash);
      s.selected_model_id = slash == std::string::npos
                                ? chosen.value
                                : chosen.value.substr(slash + 1);
      std::optional<pike::ai::ModelInfo> found;
      for (const auto& m : s.available_models) {
        if (ModelsMatch(m, s.selected_model_provider, s.selected_model_id)) {
          found = m;
          break;
        }
      }
      s.selected_model_levels = pike::ai::AvailableThinkingLevels(found);
      if (s.selected_model_levels.empty()) {
        s.selected_model_levels.push_back(pike::ai::ThinkingLevel::kOff);
      }
      const auto ov = s.model_thinking_levels.find(chosen.value);
      return EnterSettingsSubmenu(
          s, SettingsSubmenuKind::kModelThinkingLevel,
          ov != s.model_thinking_levels.end() ? ov->second : "");
    }
    case SettingsSubmenuKind::kModelThinkingLevel: {
      const std::string prov = s.selected_model_provider,
                        mid = s.selected_model_id;
      const std::string key = MakeFullModelId(prov, mid);
      std::optional<pike::ai::ThinkingLevel> parsed;
      if (chosen.value == kClearOverrideValue) {
        s.model_thinking_levels.erase(key);
      } else {
        parsed = pike::ai::ParseThinkingLevel(chosen.value);
        if (parsed) s.model_thinking_levels[key] = chosen.value;
      }
      ExitSettingsSubmenu(s);
      return IntentStep(SetModelThinkingLevelIntent{
          .provider = prov, .model_id = mid, .level = parsed});
    }
    case SettingsSubmenuKind::kNone:
      return HandledStep();
  }
  return HandledStep();
}

OverlayKeyStep HandleSettingsSubmenuKey(SettingsOverlay& s,
                                        const OverlayKeyCtx& ctx) {
  const auto opts = ActiveSubmenuOptions(s);
  const bool searchable = SubMeta(s.submenu).searchable;
  if (ctx.event.IsCtrl('c') && !s.sub.filter.Empty() && searchable) {
    s.sub.filter.Clear();
    s.sub.index = 0;
    return PreviewSettingsTheme(s, ActiveSubmenuOptions(s));
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    if (s.submenu == SettingsSubmenuKind::kThemeAutoLightPick ||
        s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick) {
      return EnterAutoThemeMenu(
          s, s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick ? 1 : 0);
    }
    if (s.submenu == SettingsSubmenuKind::kThemeSingle ||
        s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
      ExitSettingsSubmenu(s);
      return IntentStep(
          ThemeIntent{.selector = s.original_theme, .commit = false},
          /*close=*/false, /*needs_render=*/true);
    }
    if (s.submenu == SettingsSubmenuKind::kModelThinkingLevel) {
      return EnterSettingsSubmenu(
          s, SettingsSubmenuKind::kModelThinkingModel,
          MakeFullModelId(s.selected_model_provider, s.selected_model_id));
    }
    ExitSettingsSubmenu(s);
    return HandledStep(/*needs_render=*/true);
  }
  if (HandleListNavKey(s.sub, ctx.key_id, ctx.kb, opts.size())) {
    return PreviewSettingsTheme(s, opts);
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    if (!opts.empty()) {
      return ConfirmSettingsSubmenu(
          s, opts[std::min(s.sub.index, opts.size() - 1)]);
    }
    return HandledStep();
  }
  if (searchable &&
      HandleTextInputKey(s.sub.filter, ctx.event, ctx.key_id, ctx.kb)) {
    s.sub.index = 0;
    return PreviewSettingsTheme(s, ActiveSubmenuOptions(s));
  }
  return HandledStep();
}

OverlayKeyStep HandleOverlayKey(SettingsOverlay& s, const OverlayKeyCtx& ctx) {
  if (s.submenu != SettingsSubmenuKind::kNone) {
    return HandleSettingsSubmenuKey(s, ctx);
  }
  const auto vis = FilterSettingsItems(s.items, s.main.filter.value);
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm") ||
      (IsPlainText(ctx.event, " ") && s.main.filter.Empty())) {
    if (vis.empty()) return HandledStep();
    const auto& item = s.items[vis[std::min(s.main.index, vis.size() - 1)]];
    if (item.key == "theme") {
      s.saved_main_index = s.main.index;
      s.original_theme = item.value;
      const auto pair = ParseAutoTheme(item.value);
      const std::string fixed =
          item.value.find('/') == std::string::npos ? item.value : "";
      const std::string fb =
          PreferredTheme(s.available_themes, fixed, "system");
      s.light_theme =
          pair ? PreferredTheme(s.available_themes, pair->first, "system") : fb;
      s.dark_theme =
          pair ? PreferredTheme(s.available_themes, pair->second, "system")
               : fb;
      const std::string& active =
          s.terminal_appearance == ThemeAppearance::kLight ? s.light_theme
                                                           : s.dark_theme;
      s.single_theme = PreferredTheme(s.available_themes,
                                      fixed.empty() ? active : fixed, "system");
      if (pair) {
        return EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeAutomatic,
                                    "");
      }
      return EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeSingle,
                                  s.single_theme);
    }
    if (item.key == "model_thinking_levels") {
      s.saved_main_index = s.main.index;
      return EnterSettingsSubmenu(
          s, SettingsSubmenuKind::kModelThinkingModel,
          s.current_model_id.empty()
              ? MakeFullModelId(s.default_provider, s.default_model_id)
              : MakeFullModelId(s.current_provider, s.current_model_id));
    }
    return IntentStep(CycleSettingItemIntent{.key = item.key});
  }
  return DispatchStandardListKeys(
      s.main, ctx, vis.size(), [&]() { s.main.index = 0; },
      /*esc_clears_filter=*/true);
}

// ---- Model, Scoped Models, Thinking & MCP Overlays ------------------------

std::optional<std::string> DistinctModelName(const pike::ai::ModelInfo& m) {
  const auto trimmed = pike::TrimAscii(m.name);
  if (trimmed.empty()) return std::nullopt;
  auto split = [](std::string_view v) {
    std::vector<std::string> w;
    std::string cur;
    for (const char c : v) {
      if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
        cur.push_back(pike::ToLowerAsciiChar(c));
      } else if (!cur.empty()) {
        w.push_back(std::move(cur));
        cur.clear();
      }
    }
    if (!cur.empty()) w.push_back(std::move(cur));
    return w;
  };
  const auto id_words = split(m.id);
  std::unordered_set<std::string> id_set(id_words.begin(), id_words.end());
  std::string compact;
  for (const auto& w : id_words) compact += w;
  for (const auto& w : split(trimmed)) {
    if (!id_set.contains(w) &&
        !(w.size() > 1 && compact.find(w) != std::string::npos)) {
      return std::string{trimmed};
    }
  }
  return std::nullopt;
}

std::string ModelSearchText(const pike::ai::ModelInfo& m, bool leading_id,
                            bool is_default) {
  return (leading_id ? (m.id + " ") : std::string{}) + m.provider + " " +
         MakeFullModelId(m.provider, m.id) + " " + m.id +
         (m.name.empty() ? "" : " " + m.name) + (is_default ? " default" : "");
}

std::string FormatModelNameSuffix(const pike::ai::ModelInfo& m) {
  std::string meta;
  if (const auto d = DistinctModelName(m)) {
    meta += " (" + SanitizeUntrustedOneLine(*d) + ")";
  }
  if (!m.provider.empty()) meta += " [" + m.provider + "]";
  return meta;
}

std::string FormatNoModelsMessage(bool empty_source, bool empty_filter) {
  return empty_source && empty_filter ? "  No ready models \u2014 press Enter "
                                        "to run /login and connect a "
                                        "provider"
                                      : "  No matching models";
}

const std::vector<pike::ai::ModelInfo>& ActiveModelList(const ModelOverlay& m) {
  return (m.scope_scoped && !m.scoped_models.empty()) ? m.scoped_models
                                                      : m.all_models;
}

void RebuildModelVisible(ModelOverlay& m) {
  const auto& active = ActiveModelList(m);
  auto matches = FuzzyFilterIndices(
      active.size(), m.list.filter.value, [&](std::size_t i) {
        return ModelSearchText(
            active[i], false,
            ModelsMatch(active[i], m.default_provider, m.default_model_id));
      });
  const std::string lower =
      pike::ToLowerAscii(pike::TrimAscii(m.list.filter.value));
  if (lower.empty() || !std::string_view{"default"}.starts_with(lower)) {
    m.visible_indices = std::move(matches);
    return;
  }
  m.visible_indices.clear();
  for (std::size_t i = 0; i < active.size(); ++i) {
    if (ModelsMatch(active[i], m.default_provider, m.default_model_id))
      m.visible_indices.push_back(i);
  }
  for (const std::size_t i : matches) {
    if (!ModelsMatch(active[i], m.default_provider, m.default_model_id))
      m.visible_indices.push_back(i);
  }
}

void PrepareModelOverlay(
    ModelOverlay& m, bool auto_scope,
    const std::optional<std::pair<std::string, std::string>>& focus) {
  SortModelsByPriority(m.all_models, m.current_provider, m.current_model_id,
                       m.default_provider, m.default_model_id);
  SortModelsByPriority(m.scoped_models, m.current_provider, m.current_model_id,
                       m.default_provider, m.default_model_id);
  if (auto_scope)
    m.scope_scoped = !m.scoped_models.empty();
  else if (m.scoped_models.empty())
    m.scope_scoped = false;
  RebuildModelVisible(m);
  const auto& active = ActiveModelList(m);
  if (focus) {
    if (const auto pos =
            FindIndexIf(m.visible_indices.size(), [&](std::size_t i) {
              return ModelsMatch(active[m.visible_indices[i]], focus->first,
                                 focus->second);
            })) {
      m.list.index = *pos;
      return;
    }
  }
  m.list.Clamp(m.visible_indices.size());
}

std::string FormatPricing(const std::optional<pike::ai::ModelPricing>& p) {
  if (!p) return "\u2014";
  if (p->IsFree()) return "free";
  std::array<char, 64> buf{};
  std::snprintf(buf.data(), buf.size(), "$%.2f/$%.2f per 1M",
                p->input_per_million, p->output_per_million);
  return buf.data();
}

OverlaySpec RenderOverlay(ModelOverlay& m, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, "Select model");
  const auto& active = ActiveModelList(m);
  if (!m.scoped_models.empty()) {
    frame.Row(
        t.Fg(ThemeToken::kMuted, "Scope: ") +
        t.Fg(m.scope_scoped ? ThemeToken::kMuted : ThemeToken::kAccent, "all") +
        t.Fg(ThemeToken::kMuted, " | ") +
        t.Fg(m.scope_scoped ? ThemeToken::kAccent : ThemeToken::kMuted,
             "scoped") +
        "   " +
        t.Fg(ThemeToken::kDim, KeyLabel(ctx.kb, "tui.input.tab", "tab")) +
        t.Fg(ThemeToken::kMuted, " scope (all/scoped)"));
  } else {
    frame.Muted(active.empty()
                    ? "No configured providers yet"
                    : "Only showing models from configured providers (use "
                      "/login to add more)");
  }
  RenderListFilterRow(m.list, frame, "type to filter models...");
  const int st_rows =
      ((!m.error_message.empty() || !m.refresh_status.empty()) &&
       frame.avail_body() - 2 >= 5)
          ? 1
          : 0;
  if (m.visible_indices.empty()) {
    frame.Muted(FormatNoModelsMessage(active.empty(), m.list.filter.Empty()));
  } else {
    m.list.Clamp(m.visible_indices.size());
    const int det_rows = (frame.avail_body() - 2 - st_rows >= 4) ? 1 : 0;
    RenderListWindowed(
        m.list, frame, m.visible_indices.size(),
        std::max(1, frame.avail_body() - 2 - det_rows - st_rows),
        [&](std::size_t i, bool sel) {
          const auto& item = active[m.visible_indices[i]];
          std::string meta = FormatModelNameSuffix(item);
          if (item.context_window > 0)
            meta += " " + FormatCompactCount(item.context_window);
          if (item.SupportsReasoning()) meta += " [thinking]";
          if (ModelsMatch(item, m.default_provider, m.default_model_id))
            meta += " \u00b7 default";
          return Cursor(sel, t) +
                 CheckMark(
                     ModelsMatch(item, m.current_provider, m.current_model_id),
                     t) +
                 Label(sel, item.id, t) + t.Fg(ThemeToken::kMuted, meta);
        });
    if (det_rows > 0) {
      const auto& sel_m = active[m.visible_indices[m.list.index]];
      frame.Muted(
          "  Model Name: " +
          SanitizeUntrustedOneLine(sel_m.name.empty() ? sel_m.id : sel_m.name) +
          " \u00b7 Pricing: " + FormatPricing(sel_m.pricing));
    }
  }
  if (st_rows > 0) {
    if (!m.error_message.empty()) {
      frame.StatusBanner(m.error_message, ThemeToken::kError);
    } else {
      frame.StatusBanner(m.refresh_status, m.refresh_success
                                               ? ThemeToken::kSuccess
                                               : ThemeToken::kMuted);
    }
  }
  const std::string c = KeyLabel(ctx.kb, "tui.select.confirm", "enter");
  const std::string x = KeyLabel(ctx.kb, "tui.select.cancel", "esc");
  frame.Footer(active.empty() && m.list.filter.Empty()
                   ? (c + " connect provider \u00b7 " + x + " cancel")
                   : (c + " select \u00b7 " +
                      KeyLabel(ctx.kb, "app.models.save", "ctrl+s") +
                      " set default \u00b7 " + x + " cancel"));
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(ModelOverlay& m, const OverlayKeyCtx& ctx) {
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.input.tab")) {
    if (!m.scoped_models.empty()) {
      m.scope_scoped = !m.scoped_models.empty() && !m.scope_scoped;
      RebuildModelVisible(m);
      const auto& active = ActiveModelList(m);
      m.list.index =
          FindIndexIf(m.visible_indices.size(), [&](std::size_t i) {
            return ModelsMatch(active[m.visible_indices[i]], m.current_provider,
                               m.current_model_id);
          }).value_or(0);
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  }
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  if (confirm && ActiveModelList(m).empty() && m.list.filter.Empty()) {
    return IntentStep(OpenLoginIntent{}, /*close=*/true);
  }
  if ((confirm || ctx.kb.MatchesKeyId(ctx.key_id, "app.models.save")) &&
      m.list.index < m.visible_indices.size()) {
    const auto chosen = ActiveModelList(m)[m.visible_indices[m.list.index]];
    if (confirm) {
      return IntentStep(SelectModelIntent{.model = chosen.id}, /*close=*/true);
    }
    return IntentStep(SelectDefaultModelIntent{.provider = chosen.provider,
                                               .model_id = chosen.id},
                      /*close=*/true);
  }
  return DispatchStandardListKeys(m.list, ctx, m.visible_indices.size(), [&]() {
    RebuildModelVisible(m);
    m.list.index = 0;
  });
}

std::optional<std::vector<std::string>> NormalizeScopedEnabled(
    std::vector<std::string> list, const std::vector<std::string>& all_ids) {
  if (list.size() == all_ids.size()) {
    std::unordered_set<std::string> set(list.begin(), list.end());
    if (std::all_of(all_ids.begin(), all_ids.end(),
                    [&](const auto& id) { return set.contains(id); })) {
      return std::nullopt;
    }
  }
  return list;
}

void RebuildScopedItems(ScopedModelsOverlay& s) {
  s.all_ids.clear();
  std::unordered_map<std::string, pike::ai::ModelInfo> by_id;
  for (const auto& m : s.all_models) {
    const std::string full = MakeFullModelId(m.provider, m.id);
    if (by_id.try_emplace(full, m).second) s.all_ids.push_back(full);
  }
  std::vector<ScopedModelRow> ordered;
  if (!s.enabled_ids) {
    for (const auto& id : s.all_ids)
      ordered.push_back({id, by_id.at(id), true, true});
  } else {
    std::unordered_set<std::string> seen;
    for (const auto& id : *s.enabled_ids) {
      if (!seen.insert(id).second) continue;
      const auto it = by_id.find(id);
      ordered.push_back(
          it != by_id.end()
              ? ScopedModelRow{id, it->second, true, true}
              : ScopedModelRow{id, pike::ai::ModelInfo{.id = id}, false, true});
    }
    for (const auto& id : s.all_ids) {
      if (!seen.contains(id))
        ordered.push_back({id, by_id.at(id), true, false});
    }
  }
  if (s.list.filter.Empty()) {
    s.items = std::move(ordered);
  } else {
    s.items.clear();
    for (const std::size_t i : FuzzyFilterIndices(
             ordered.size(), s.list.filter.value, [&](std::size_t j) {
               return ordered[j].available
                          ? ModelSearchText(ordered[j].model, true, false)
                          : ordered[j].full_id;
             })) {
      s.items.push_back(std::move(ordered[i]));
    }
  }
  s.list.Clamp(s.items.size());
}

void MutateScopedIds(ScopedModelsOverlay& s,
                     const std::vector<std::string>& targets, bool enable) {
  auto cur = s.enabled_ids.value_or(s.all_ids);
  if (enable) {
    std::unordered_set<std::string> present(cur.begin(), cur.end());
    for (const auto& id : targets) {
      if (present.insert(id).second) cur.push_back(id);
    }
    s.enabled_ids = NormalizeScopedEnabled(std::move(cur), s.all_ids);
  } else {
    std::unordered_set<std::string> rm(targets.begin(), targets.end());
    std::erase_if(cur, [&](const auto& id) { return rm.contains(id); });
    s.enabled_ids = std::move(cur);
  }
}

OverlaySpec RenderOverlay(ScopedModelsOverlay& s, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, "Scoped models");
  std::string count_text = "all enabled";
  if (s.enabled_ids) {
    std::unordered_set<std::string> avail(s.all_ids.begin(), s.all_ids.end());
    const std::size_t unavail = static_cast<std::size_t>(
        std::count_if(s.enabled_ids->begin(), s.enabled_ids->end(),
                      [&](const auto& id) { return !avail.contains(id); }));
    count_text =
        std::to_string(s.enabled_ids->size() - unavail) + "/" +
        std::to_string(s.all_ids.size()) + " enabled" +
        (unavail > 0 ? (" · " + std::to_string(unavail) + " unavailable") : "");
  }
  std::string footer = t.Fg(
      ThemeToken::kDim,
      KeyLabel(ctx.kb, "tui.select.confirm", "enter") + " toggle · " +
          KeyLabel(ctx.kb, "app.models.enable_all", "ctrl+a") + " all · " +
          KeyLabel(ctx.kb, "app.models.clear_all", "ctrl+x") + " clear · " +
          KeyLabel(ctx.kb, "app.models.toggle_provider", "ctrl+p") +
          " provider · " + KeyLabel(ctx.kb, "app.models.reorder_up", "alt+up") +
          "/" + KeyLabel(ctx.kb, "app.models.reorder_down", "alt+down") +
          " reorder · " + KeyLabel(ctx.kb, "app.models.save", "ctrl+s") +
          " save · " + count_text);
  if (s.is_dirty) footer += " " + t.Fg(ThemeToken::kWarning, "(unsaved)");

  const int avail = std::max(
      1,
      frame.avail_body() -
          (static_cast<int>(WrapAnsiText(footer, frame.inner_w()).size()) - 1));
  frame.Muted("Enable/disable models for Ctrl+P cycling");
  RenderListFilterRow(s.list, frame, "type to filter models...");
  const int st_rows = (!s.refresh_status.empty() && avail - 2 >= 5) ? 1 : 0;

  if (s.items.empty()) {
    frame.Muted(
        FormatNoModelsMessage(s.all_models.empty(), s.list.filter.Empty()));
  } else {
    s.list.Clamp(s.items.size());
    const int det_rows = (avail - 2 - st_rows >= 4) ? 1 : 0;
    RenderListWindowed(
        s.list, frame, s.items.size(),
        std::max(1, avail - 2 - det_rows - st_rows),
        [&](std::size_t i, bool sel) {
          const auto& item = s.items[i];
          const auto& base_id = item.available ? item.model.id : item.full_id;
          return Cursor(sel, t) + CheckMark(item.available && item.enabled, t) +
                 ((sel || item.available)
                      ? Label(sel, base_id, t)
                      : t.Strikethrough(t.Fg(ThemeToken::kMuted, base_id))) +
                 t.Fg(ThemeToken::kMuted,
                      item.available ? FormatModelNameSuffix(item.model)
                                     : std::string{" [unavailable]"});
        });
    if (det_rows > 0) {
      const auto& sel = s.items[s.list.index];
      frame.Muted("  " + (sel.available
                              ? ("Model Name: " +
                                 SanitizeUntrustedOneLine(sel.model.name.empty()
                                                              ? sel.model.id
                                                              : sel.model.name))
                              : std::string{"Model unavailable"}));
    }
  }
  if (st_rows > 0) frame.StatusBanner(s.refresh_status, s.refresh_color);
  frame.Footer(footer, /*raw_styled=*/true, /*wrap=*/true);
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(ScopedModelsOverlay& s,
                                const OverlayKeyCtx& ctx) {
  auto apply = [&]() {
    s.is_dirty = true;
    RebuildScopedItems(s);
    return IntentStep(ApplyScopedModelsIntent{
        .enabled_model_ids = s.enabled_ids, .persist = false});
  };
  if (const bool up = ctx.kb.MatchesKeyId(ctx.key_id, "app.models.reorder_up");
      up || ctx.kb.MatchesKeyId(ctx.key_id, "app.models.reorder_down")) {
    if (!s.enabled_ids || s.list.index >= s.items.size()) return HandledStep();
    const std::string target = s.items[s.list.index].full_id;
    auto& list = *s.enabled_ids;
    const auto it = std::find(list.begin(), list.end(), target);
    if (it == list.end()) return HandledStep();
    const auto idx = static_cast<std::size_t>(it - list.begin());
    if ((up && idx == 0) || (!up && idx + 1 >= list.size()))
      return HandledStep();
    std::swap(list[idx], list[up ? idx - 1 : idx + 1]);
    s.is_dirty = true;
    RebuildScopedItems(s);
    if (const auto pos = FindIndexIf(s.items.size(), [&](std::size_t i) {
          return s.items[i].full_id == target;
        })) {
      s.list.index = *pos;
    }
    return IntentStep(ApplyScopedModelsIntent{
        .enabled_model_ids = s.enabled_ids, .persist = false});
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm") ||
      (IsPlainText(ctx.event, " ") && s.list.filter.Empty())) {
    if (s.list.index < s.items.size()) {
      const auto& row = s.items[s.list.index];
      MutateScopedIds(s, {row.full_id}, !row.enabled);
      return apply();
    }
    return HandledStep();
  }
  if (const bool en = ctx.kb.MatchesKeyId(ctx.key_id, "app.models.enable_all");
      en || ctx.kb.MatchesKeyId(ctx.key_id, "app.models.clear_all")) {
    if (s.list.filter.Empty()) {
      s.enabled_ids =
          en ? std::nullopt
             : std::optional<std::vector<std::string>>{std::in_place};
    } else {
      std::vector<std::string> vis_ids;
      for (const auto& r : s.items) vis_ids.push_back(r.full_id);
      MutateScopedIds(s, vis_ids, en);
    }
    return apply();
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "app.models.toggle_provider")) {
    if (s.list.index >= s.items.size() || !s.items[s.list.index].available)
      return HandledStep();
    const std::string prov = s.items[s.list.index].model.provider;
    std::vector<std::string> pids;
    for (const auto& m : s.all_models) {
      if (m.provider == prov) pids.push_back(MakeFullModelId(m.provider, m.id));
    }
    const auto& cur = s.enabled_ids ? *s.enabled_ids : s.all_ids;
    std::unordered_set<std::string> set(cur.begin(), cur.end());
    const bool all_on =
        std::all_of(pids.begin(), pids.end(),
                    [&](const auto& id) { return set.contains(id); });
    MutateScopedIds(s, pids, !all_on);
    return apply();
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "app.models.save")) {
    s.is_dirty = false;
    return IntentStep(ApplyScopedModelsIntent{
        .enabled_model_ids = s.enabled_ids, .persist = true});
  }
  return DispatchStandardListKeys(s.list, ctx, s.items.size(), [&]() {
    if (!s.list.filter.Empty()) s.list.index = 0;
    RebuildScopedItems(s);
  });
}

OverlaySpec RenderOverlay(ThinkingOverlay& th, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h,
                   "Thinking Level (current: " + ctx.base.thinking_level + ")");
  frame.Muted(KeyLabel(ctx.kb, "app.thinking.cycle", "shift+tab") +
              " cycles thinking levels in-session");
  RenderListFilterRow(th.list, frame, "type to filter thinking levels...");
  if (th.visible_indices.empty()) {
    frame.Muted("  No matching thinking levels");
  } else {
    RenderListWindowed(
        th.list, frame, th.visible_indices.size(),
        std::max(1, frame.avail_body() - 2), [&](std::size_t i, bool sel) {
          const auto lvl = th.levels[th.visible_indices[i]];
          const std::string name{pike::ai::ThinkingLevelName(lvl)};
          std::string desc{ThinkingDesc(lvl)};
          if (th.default_level && name == *th.default_level)
            desc += " · default";
          return Cursor(sel, t) + CheckMark(name == th.current_level, t) +
                 Label(sel, PadToWidth(name, 10), t) + " " +
                 t.Fg(ThemeToken::kMuted, desc);
        });
  }
  frame.Footer(KeyLabel(ctx.kb, "tui.select.confirm", "enter") +
               " to select · " +
               KeyLabel(ctx.kb, "app.thinking.save", "ctrl+s") +
               " to set as default · " +
               KeyLabel(ctx.kb, "tui.select.cancel", "esc") + " to cancel");
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(ThinkingOverlay& th, const OverlayKeyCtx& ctx) {
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  if ((confirm || ctx.kb.MatchesKeyId(ctx.key_id, "app.thinking.save")) &&
      th.list.index < th.visible_indices.size()) {
    const auto chosen = th.levels[th.visible_indices[th.list.index]];
    return IntentStep(
        ThinkingLevelIntent{.level = chosen, .save_default = !confirm},
        /*close=*/true);
  }
  const auto prev =
      th.list.index < th.visible_indices.size()
          ? std::optional{th.levels[th.visible_indices[th.list.index]]}
          : std::nullopt;
  return DispatchStandardListKeys(
      th.list, ctx, th.visible_indices.size(), [&]() {
        th.visible_indices = FilterPreserveOrder(
            th.levels.size(), th.list.filter.value, [&](std::size_t i) {
              return std::string{pike::ai::ThinkingLevelName(th.levels[i])} +
                     " " + std::string{ThinkingDesc(th.levels[i])};
            });
        th.list.index =
            (!th.list.filter.Empty() && prev)
                ? FindIndexIf(th.visible_indices.size(),
                              [&](std::size_t i) {
                                return th.levels[th.visible_indices[i]] ==
                                       *prev;
                              })
                      .value_or(0)
                : 0;
      });
}

void RebuildMcpVisible(McpOverlay& mcp) {
  const std::string selected =
      (mcp.list.index < mcp.visible_indices.size() &&
       mcp.visible_indices[mcp.list.index] < mcp.servers.size())
          ? mcp.servers[mcp.visible_indices[mcp.list.index]].name
          : "";
  mcp.visible_indices = FilterPreserveOrder(
      mcp.servers.size(), mcp.list.filter.value, [&](std::size_t i) {
        const auto& s = mcp.servers[i];
        return s.name + " " +
               std::string{pike::tools::McpServerStateToString(s.state)} + " " +
               std::string{pike::tools::ToolExposureToString(s.exposure)};
      });
  if (const auto pos =
          selected.empty()
              ? std::nullopt
              : FindIndexIf(mcp.visible_indices.size(), [&](std::size_t i) {
                  return mcp.servers[mcp.visible_indices[i]].name == selected;
                })) {
    mcp.list.index = *pos;
  } else {
    mcp.list.Clamp(mcp.visible_indices.size());
  }
}

OverlaySpec RenderOverlay(McpOverlay& mcp, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, "MCP servers");
  int used = 0;
  if (mcp.search_active || !mcp.list.filter.Empty()) {
    RenderListFilterRow(mcp.list, frame, "type to filter MCP servers...");
    ++used;
  }
  if (mcp.visible_indices.empty()) {
    frame.Muted("  (no matching MCP servers)");
  } else {
    RenderListWindowed(
        mcp.list, frame, mcp.visible_indices.size(),
        std::max(1, frame.avail_body() - used), [&](std::size_t i, bool sel) {
          const auto& srv = mcp.servers[mcp.visible_indices[i]];
          const ThemeToken tok =
              srv.state == pike::tools::McpServerState::kConnected
                  ? ThemeToken::kSuccess
              : srv.state == pike::tools::McpServerState::kNeedsAuth
                  ? ThemeToken::kWarning
              : srv.state == pike::tools::McpServerState::kFailed
                  ? ThemeToken::kError
                  : ThemeToken::kMuted;
          return Cursor(sel, t) + Label(sel, srv.name, t) + " " +
                 t.Fg(tok, "(" +
                               std::string{pike::tools::McpServerStateToString(
                                   srv.state)} +
                               ")") +
                 t.Fg(ThemeToken::kMuted,
                      "  " +
                          std::string{
                              pike::tools::ToolExposureToString(srv.exposure)} +
                          " tools=" + std::to_string(srv.tool_count)) +
                 (srv.error_message.empty()
                      ? ""
                      : (" " +
                         t.Fg(ThemeToken::kError,
                              SanitizeUntrustedOneLine(srv.error_message))));
        });
  }
  frame.Footer("Enter toggle, r reconnect, e exposure, / search, Esc");
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(McpOverlay& mcp, const OverlayKeyCtx& ctx) {
  if (ctx.event.IsCtrl('c') ||
      ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    if (!mcp.list.filter.Empty()) {
      mcp.list.filter.Clear();
      RebuildMcpVisible(mcp);
      return HandledStep(/*needs_render=*/true);
    }
    if (mcp.search_active) {
      mcp.search_active = false;
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  if (mcp.search_active &&
      HandleTextInputKey(mcp.list.filter, ctx.event, ctx.key_id, ctx.kb)) {
    RebuildMcpVisible(mcp);
    mcp.list.index = 0;
    return HandledStep(/*needs_render=*/true);
  }
  if (HandleListNavKey(mcp.list, ctx.key_id, ctx.kb,
                       mcp.visible_indices.size())) {
    return HandledStep(/*needs_render=*/true);
  }
  if (!mcp.search_active && IsPlainText(ctx.event, "/")) {
    mcp.search_active = true;
    return HandledStep(/*needs_render=*/true);
  }
  if (mcp.list.index >= mcp.visible_indices.size()) return HandledStep();
  const auto& sel = mcp.servers[mcp.visible_indices[mcp.list.index]];
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    return IntentStep(McpSubcommandIntent{
        .argument = (sel.enabled ? "disable " : "enable ") + sel.name});
  }
  if (!mcp.search_active && IsPlainText(ctx.event, "r")) {
    return IntentStep(McpSubcommandIntent{.argument = "reconnect " + sel.name});
  }
  if (!mcp.search_active && IsPlainText(ctx.event, "e")) {
    const std::string_view next =
        sel.exposure == pike::tools::ToolExposure::kDeferred ? "direct"
        : sel.exposure == pike::tools::ToolExposure::kDirect ? "hidden"
                                                             : "deferred";
    return IntentStep(McpSubcommandIntent{.argument = "exposure " + sel.name +
                                                      " " + std::string{next}});
  }
  return HandledStep();
}

// ---- Provider Overlay -----------------------------------------------------

struct ProtocolChoice {
  pike::ai::ProviderProtocol protocol;
  std::string_view name, desc;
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
  pike::ai::ProviderAuthMode mode;
  std::string_view label, desc;
};
constexpr std::array<AuthModeChoice, 3> kAuthModeChoices = {{
    {pike::ai::ProviderAuthMode::kStoredKey, "Saved API key (masked)",
     "Stored in mode-0600 provider-credentials.json"},
    {pike::ai::ProviderAuthMode::kEnvVar, "Environment variable",
     "Read key from api_key_env at runtime"},
    {pike::ai::ProviderAuthMode::kNoAuth, "Loopback no-auth",
     "Unauthenticated localhost / 127.0.0.1 / [::1]"},
}};

const ProviderOverlayEntry* FindProviderEntry(
    const std::vector<ProviderOverlayEntry>& entries, std::string_view name) {
  for (const auto& e : entries) {
    if (!e.is_add_custom && e.status.name == name) return &e;
  }
  return nullptr;
}

std::vector<ProviderAuthChoice> BuildProviderAuthChoices(
    std::string_view name) {
  std::vector<ProviderAuthChoice> out;
  if (const auto* oauth = pike::ai::FindBuiltinOAuthProvider(name)) {
    if (oauth->default_flow == pike::ai::OAuthFlowKind::kDeviceCode) {
      out.push_back({ProviderAuthChoiceKind::kOAuthDeviceCode,
                     "Sign in with " + std::string{oauth->display_name},
                     "Device code OAuth"});
    } else {
      out.push_back({ProviderAuthChoiceKind::kOAuthBrowser,
                     "Sign in with " + std::string{oauth->display_name},
                     "Browser OAuth"});
      if (oauth->supports_device_code) {
        out.push_back({ProviderAuthChoiceKind::kOAuthDeviceCode,
                       "Sign in with device code",
                       "Headless / SSH device authorization"});
      }
    }
    if (oauth->supports_api_key) {
      out.push_back({ProviderAuthChoiceKind::kApiKey, "Enter API key",
                     "Saved to mode-0600 credential store"});
    }
    return out;
  }
  out.push_back({ProviderAuthChoiceKind::kApiKey, "Enter API key",
                 "Saved to mode-0600 credential store"});
  return out;
}

bool HasStoredProviderCred(const ProviderOverlayEntry& e) noexcept {
  return !e.is_add_custom &&
         (e.has_stored_key ||
          e.status.auth_source == pike::ai::ProviderAuthSource::kStored);
}

std::vector<ProviderOverlayAction> BuildProviderActions(
    const ProviderOverlayEntry& e) {
  std::vector<ProviderOverlayAction> acts;
  const auto* oauth = pike::ai::FindBuiltinOAuthProvider(e.status.name);
  if (oauth != nullptr) {
    if (oauth->default_flow == pike::ai::OAuthFlowKind::kDeviceCode) {
      acts.push_back({ProviderActionKind::kOAuthDeviceCode,
                      "Sign in with " + std::string{oauth->display_name},
                      "Device code OAuth"});
    } else {
      acts.push_back({ProviderActionKind::kOAuthLogin,
                      "Sign in with " + std::string{oauth->display_name},
                      "Browser OAuth"});
      if (oauth->supports_device_code) {
        acts.push_back({ProviderActionKind::kOAuthDeviceCode,
                        "Sign in with device code",
                        "Headless / SSH device authorization"});
      }
    }
  }
  if (oauth == nullptr || oauth->supports_api_key) {
    acts.push_back(
        {ProviderActionKind::kSetApiKey,
         e.has_stored_key ? "Update stored API key" : "Enter API key (masked)",
         "Saved to mode-0600 credential store"});
  }
  acts.push_back({ProviderActionKind::kTestConnection,
                  "Test /models connection",
                  "Live probe & refresh model catalog"});
  if (HasStoredProviderCred(e)) {
    acts.push_back({ProviderActionKind::kLogoutKey,
                    "Remove stored credentials (logout)",
                    "Delete saved credentials from 0600 store"});
  }
  if (!e.status.is_preset || e.status.configured) {
    acts.push_back({ProviderActionKind::kRemoveProvider,
                    e.status.is_preset ? "Reset custom preset override"
                                       : "Remove custom provider",
                    "Remove from config.json and credential store"});
  }
  return acts;
}

void SetProviderBanner(ProviderOverlay& p, std::string msg = {},
                       ThemeToken color = ThemeToken::kMuted) {
  p.status_banner = std::move(msg);
  p.status_color = color;
}

void WipeProviderSecrets(ProviderOverlay& p) noexcept {
  p.secret.Wipe();
  p.oauth.manual_input.Wipe();
  WipeSecretString(p.draft.api_key);
}

void BeginProviderOAuth(ProviderOverlay& p, bool device_code,
                        ProviderOverlayMode back_mode, bool direct_entry) {
  p.oauth.Clear();
  p.oauth.is_device_code = device_code;
  p.oauth.back_mode = back_mode;
  p.oauth.direct_entry = direct_entry;
  p.oauth.status_text = device_code ? "Requesting device authorization code..."
                                    : "Starting OAuth login...";
  SetProviderBanner(p);
  p.mode = ProviderOverlayMode::kOAuthFlow;
}

std::string AuthBadgeLabel(const pike::ai::ProviderStatus& st) {
  if (st.auth_mode == pike::ai::RouteAuthMode::kOAuthBearer) return "oauth";
  if (st.auth_source == pike::ai::ProviderAuthSource::kStored) return "api key";
  return std::string{pike::ai::ProviderAuthSourceName(st.auth_source)};
}

std::string UnconfiguredCapabilityLabel(const pike::ai::ProviderStatus& st) {
  if (const auto* oauth = pike::ai::FindBuiltinOAuthProvider(st.name)) {
    return oauth->supports_api_key ? "OAuth \u00b7 API key" : "OAuth";
  }
  return st.is_preset ? "API key" : "not configured";
}

int ComputeProviderNameColumnWidth(
    const std::vector<ProviderOverlayEntry>& entries) {
  int max_w = 14;
  for (const auto& e : entries) {
    if (e.is_add_custom) continue;
    const int w = VisibleWidth(SanitizeUntrustedOneLine(e.status.name));
    if (w > max_w) max_w = w;
  }
  return std::min(max_w, 22);
}

std::string FormatProviderListRow(const ProviderOverlayEntry& e, bool sel,
                                  int name_col_w, const Theme& t) {
  if (e.is_add_custom) {
    const std::string lbl = t.Fg(ThemeToken::kAccent, "+ Add custom gateway");
    return Cursor(sel, t) + (sel ? t.Bold(lbl) : lbl);
  }
  const std::string name =
      PadToWidth(SanitizeUntrustedOneLine(e.status.name), name_col_w);
  if (e.status.ready) {
    const std::string st =
        e.unreachable
            ? ("  " + t.Fg(ThemeToken::kError, "unreachable") +
               (e.probe_note.empty()
                    ? ""
                    : (" " + t.Fg(ThemeToken::kMuted,
                                  "(" + SanitizeUntrustedOneLine(e.probe_note) +
                                      ")"))))
            : ("  " +
               t.Fg(ThemeToken::kSuccess,
                    "ready \u00b7 " + std::to_string(e.status.model_count) +
                        (e.status.model_count == 1 ? " model" : " models")));
    return Cursor(sel, t) + Label(sel, name, t) + st +
           t.Fg(ThemeToken::kMuted, "  [" + AuthBadgeLabel(e.status) + "]");
  }
  const bool has_config_error =
      !e.status.protocol.has_value() && !e.status.missing_reason.empty();
  return Cursor(sel, t) + Label(sel, name, t) + "  " +
         (has_config_error
              ? t.Fg(ThemeToken::kError,
                     SanitizeUntrustedOneLine(e.status.missing_reason))
              : t.Fg(ThemeToken::kDim, UnconfiguredCapabilityLabel(e.status)));
}

std::string ProviderSearchText(const ProviderOverlayEntry& e) {
  if (e.is_add_custom) return "add custom gateway endpoint provider";
  const std::string proto =
      e.status.protocol
          ? std::string{pike::ai::ProviderProtocolName(*e.status.protocol)}
          : e.status.protocol_name;
  std::string extra;
  if (const auto* oauth = pike::ai::FindBuiltinOAuthProvider(e.status.name)) {
    extra = " oauth " + std::string{oauth->display_name};
  }
  return e.status.name + " " + proto + extra +
         (e.status.ready ? " ready" : " inactive");
}

void RebuildProviderVisible(ProviderOverlay& p,
                            std::optional<std::string_view> preserve_name = {},
                            bool preserve_add = false) {
  p.visible_indices = FuzzyFilterIndices(
      p.entries.size(), p.list.filter.value,
      [&](std::size_t i) { return ProviderSearchText(p.entries[i]); });
  if (preserve_add || (preserve_name && !preserve_name->empty())) {
    if (const auto pos =
            FindIndexIf(p.visible_indices.size(), [&](std::size_t i) {
              const auto& e = p.entries[p.visible_indices[i]];
              return (preserve_add && e.is_add_custom) ||
                     (!preserve_add && !e.is_add_custom && preserve_name &&
                      e.status.name == *preserve_name);
            })) {
      p.list.index = *pos;
      return;
    }
  }
  p.list.Clamp(p.visible_indices.size());
}

std::string ProviderTitle(const ProviderOverlay& p, std::string_view target) {
  switch (p.mode) {
    case ProviderOverlayMode::kList:
      return "Login";
    case ProviderOverlayMode::kLogoutList:
      return "Logout provider";
    case ProviderOverlayMode::kActions:
      return "Provider: " + std::string{target};
    case ProviderOverlayMode::kAuthMethod:
      return "Login: " + std::string{target};
    case ProviderOverlayMode::kOAuthFlow:
      return "Sign in: " + std::string{target};
    case ProviderOverlayMode::kApiKeyInput:
      return "API Key: " + std::string{target};
    case ProviderOverlayMode::kAddName:
      return "Add custom gateway (1/4: Name)";
    case ProviderOverlayMode::kAddUrl:
      return "Add custom gateway (2/4: Base URL)";
    case ProviderOverlayMode::kAddProtocol:
      return "Add custom gateway (3/4: Wire protocol)";
    case ProviderOverlayMode::kAddAuthMode:
      return "Add custom gateway (4/4: Authentication)";
    case ProviderOverlayMode::kAddAuthValue:
      return p.draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey
                 ? "Add custom gateway (API key)"
                 : "Add custom gateway (Env variable)";
    case ProviderOverlayMode::kAddConfirmHttp:
      return "Confirm plaintext HTTP endpoint";
    case ProviderOverlayMode::kProbing:
      return "Probing provider...";
  }
  return "Login";
}

void RenderProviderChoices(ProviderOverlay& p, ModalFrame& frame,
                           const Theme& t, std::size_t count, auto make_item) {
  if (count > 0) p.sub_index = std::min(p.sub_index, count - 1);
  for (std::size_t i = 0; i < count; ++i) {
    const auto [lbl, det, dim] = make_item(i);
    const bool sel = i == p.sub_index;
    frame.ItemRow(sel, Cursor(sel, t) + Label(sel, lbl, t, dim) + "  " +
                           t.Fg(ThemeToken::kMuted, det));
  }
}

void RenderProviderTextStep(ModalFrame& frame, std::string_view prompt,
                            std::string_view field, const TextInputState& in) {
  frame.Muted(prompt);
  frame.InputRow(field, DisplayTextInput(in));
}

void RenderProviderListBody(ProviderOverlay& p, ModalFrame& frame,
                            const Theme& t) {
  const bool is_logout = p.mode == ProviderOverlayMode::kLogoutList;
  frame.Muted(is_logout
                  ? "Remove stored credentials (env vars and config.json stay "
                    "unchanged)"
                  : "Select a provider to sign in");
  RenderListFilterRow(p.list, frame,
                      is_logout ? "type to filter logged-in providers..."
                                : "type to filter providers...");
  const int rows =
      std::max(1, frame.avail_body() - 2 - (p.status_banner.empty() ? 0 : 1));
  if (p.visible_indices.empty()) {
    frame.Muted(p.entries.empty() ? "  No providers available"
                                  : "  No matching providers");
    return;
  }
  p.list.Clamp(p.visible_indices.size());
  const int name_col_w = ComputeProviderNameColumnWidth(p.entries);
  RenderListWindowed(p.list, frame, p.visible_indices.size(), rows,
                     [&](std::size_t i, bool sel) {
                       return FormatProviderListRow(
                           p.entries[p.visible_indices[i]], sel, name_col_w, t);
                     });
}

void RenderProviderActionsBody(ProviderOverlay& p, ModalFrame& frame,
                               const Theme& t) {
  if (const auto* e = FindProviderEntry(p.entries, p.target_provider)) {
    const std::string proto =
        e->status.protocol
            ? std::string{pike::ai::ProviderProtocolName(*e->status.protocol)}
            : e->status.protocol_name;
    const std::string url = SanitizeUntrustedOneLine(e->status.base_url);
    frame.Muted("  Protocol: " + proto +
                "  URL: " + (url.empty() ? "\u2014" : url));
    const bool has_config_error =
        !e->status.protocol.has_value() && !e->status.missing_reason.empty();
    const std::string st =
        e->status.ready
            ? (e->unreachable
                   ? "Status: unreachable"
                   : ("Status: ready \u00b7 " +
                      std::to_string(e->status.model_count) +
                      (e->status.model_count == 1 ? " model" : " models") +
                      " [" + AuthBadgeLabel(e->status) + "]"))
            : (has_config_error ? ("Status: " + SanitizeUntrustedOneLine(
                                                    e->status.missing_reason))
                                : "Status: not configured");
    frame.Row(t.Fg(e->unreachable || has_config_error ? ThemeToken::kError
                                                      : ThemeToken::kDim,
                   "  " + st));
  }
  frame.Blank();
  RenderProviderChoices(p, frame, t, p.actions.size(), [&](std::size_t i) {
    return std::tuple<std::string_view, std::string_view, bool>{
        p.actions[i].label, p.actions[i].detail, false};
  });
}

void RenderProviderOAuthBody(const ProviderOverlay& p, ModalFrame& frame,
                             const Theme& t, bool hyperlinks_enabled) {
  if (p.oauth.is_device_code) {
    if (p.oauth.verification_uri.empty()) {
      frame.Row(t.Fg(ThemeToken::kAccent,
                     "  " + SanitizeUntrustedOneLine(
                                p.oauth.status_text.empty()
                                    ? "Requesting device authorization "
                                      "code..."
                                    : p.oauth.status_text)));
      return;
    }
    frame.Muted("  1. Open this URL in any browser:");
    const std::string verification_uri =
        SanitizeUntrustedOneLine(p.oauth.verification_uri);
    frame.WrappedBlock(
        FormatHyperlink(verification_uri, verification_uri, hyperlinks_enabled),
        3, ThemeToken::kAccent);
    frame.Blank();
    frame.Row("  " + t.Fg(ThemeToken::kMuted, "2. Enter code: ") +
              t.Bold(t.Fg(ThemeToken::kAccent,
                          SanitizeUntrustedOneLine(p.oauth.user_code))));
    frame.Blank();
    frame.Row(t.Fg(
        p.oauth.exchanging ? ThemeToken::kAccent : ThemeToken::kMuted,
        "  " + SanitizeUntrustedOneLine(p.oauth.status_text.empty()
                                            ? "Waiting for authorization..."
                                            : p.oauth.status_text)));
    return;
  }
  if (p.oauth.authorize_url.empty()) {
    frame.Row(
        t.Fg(ThemeToken::kAccent,
             "  " + SanitizeUntrustedOneLine(p.oauth.status_text.empty()
                                                 ? "Starting OAuth login..."
                                                 : p.oauth.status_text)));
    return;
  }
  frame.Muted("  Open in browser:");
  const std::string authorize_url =
      SanitizeUntrustedOneLine(p.oauth.authorize_url);
  frame.WrappedBlock(
      FormatHyperlink(authorize_url, authorize_url, hyperlinks_enabled), 5,
      ThemeToken::kAccent);
  frame.Blank();
  frame.WrappedBlock(
      SanitizeUntrustedOneLine(p.oauth.status_text.empty()
                                   ? "Waiting for browser callback..."
                                   : p.oauth.status_text),
      2, p.oauth.exchanging ? ThemeToken::kAccent : ThemeToken::kMuted);
  if (!p.oauth.exchanging) {
    frame.Muted("  Or paste the redirect URL / authorization code:");
    frame.InputRow("  Code/URL: ", DisplayTextInput(p.oauth.manual_input));
  }
}

std::string FormatProviderFooter(const ProviderOverlay& p,
                                 const KeybindingsManager* kb) {
  const std::string c = KeyLabel(kb, "tui.select.confirm", "enter");
  const std::string x = KeyLabel(kb, "tui.select.cancel", "esc");
  switch (p.mode) {
    case ProviderOverlayMode::kList:
      return c + " select \u00b7 " + x + " close";
    case ProviderOverlayMode::kLogoutList:
      return c + " logout \u00b7 " + x + " cancel";
    case ProviderOverlayMode::kActions:
      return c + " run \u00b7 " + x + " back";
    case ProviderOverlayMode::kAuthMethod:
      return c + " select \u00b7 " + x +
             (p.auth_method_direct_entry ? " close" : " back");
    case ProviderOverlayMode::kOAuthFlow: {
      const char* back = p.oauth.direct_entry ? " cancel" : " back";
      if (!p.oauth.is_device_code && !p.oauth.exchanging &&
          !p.oauth.authorize_url.empty()) {
        return c + " submit code \u00b7 " + x + back;
      }
      return x + back;
    }
    case ProviderOverlayMode::kApiKeyInput:
      return c + " save & probe \u00b7 " + x +
             (p.api_key_direct_entry ? " close" : " back");
    case ProviderOverlayMode::kAddConfirmHttp:
      return c + "/y confirm insecure http:// \u00b7 " + x + "/n back";
    case ProviderOverlayMode::kProbing:
      return x + " close";
    default:
      return c + " next \u00b7 " + x + " back";
  }
}

OverlaySpec RenderOverlay(ProviderOverlay& p, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  const std::string target = SanitizeUntrustedOneLine(p.target_provider);
  const std::string draft_name = SanitizeUntrustedOneLine(p.draft.name);
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, ProviderTitle(p, target));

  switch (p.mode) {
    case ProviderOverlayMode::kList:
    case ProviderOverlayMode::kLogoutList:
      RenderProviderListBody(p, frame, t);
      break;
    case ProviderOverlayMode::kActions:
      RenderProviderActionsBody(p, frame, t);
      break;
    case ProviderOverlayMode::kAuthMethod:
      frame.Muted("  Select authentication method:");
      frame.Blank();
      RenderProviderChoices(
          p, frame, t, p.auth_choices.size(), [&](std::size_t i) {
            return std::tuple<std::string_view, std::string_view, bool>{
                p.auth_choices[i].label, p.auth_choices[i].detail, false};
          });
      break;
    case ProviderOverlayMode::kOAuthFlow:
      RenderProviderOAuthBody(p, frame, t, ctx.hyperlinks);
      break;
    case ProviderOverlayMode::kApiKeyInput:
      RenderProviderTextStep(frame,
                             "  Enter API key for " + target +
                                 " (saved to mode-0600 credential store):",
                             "  API key: ", p.secret);
      break;
    case ProviderOverlayMode::kAddName:
      RenderProviderTextStep(
          frame,
          "  Choose a short provider name (letters, digits, '-', '_', '.'):",
          "  Name: ", p.input);
      break;
    case ProviderOverlayMode::kAddUrl:
      RenderProviderTextStep(frame,
                             "  Base URL for '" + draft_name +
                                 "' (e.g. https://gateway.example.com/v1 or "
                                 "http://127.0.0.1:4000/v1):",
                             "  Base URL: ", p.input);
      break;
    case ProviderOverlayMode::kAddProtocol:
      frame.Muted("  Select wire protocol for '" + draft_name + "':");
      RenderProviderChoices(
          p, frame, t, kProtocolChoices.size(), [&](std::size_t i) {
            return std::tuple<std::string_view, std::string_view, bool>{
                kProtocolChoices[i].name, kProtocolChoices[i].desc, false};
          });
      break;
    case ProviderOverlayMode::kAddAuthMode:
      frame.Muted("  Select authentication mode for '" + draft_name + "':");
      RenderProviderChoices(
          p, frame, t, kAuthModeChoices.size(), [&](std::size_t i) {
            return std::tuple<std::string_view, std::string_view, bool>{
                kAuthModeChoices[i].label, kAuthModeChoices[i].desc,
                kAuthModeChoices[i].mode ==
                        pike::ai::ProviderAuthMode::kNoAuth &&
                    !p.draft.is_loopback};
          });
      break;
    case ProviderOverlayMode::kAddAuthValue:
      if (p.draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey) {
        RenderProviderTextStep(frame,
                               "  Enter API key for '" + draft_name +
                                   "' (saved to mode-0600 credential store):",
                               "  API key: ", p.secret);
      } else {
        RenderProviderTextStep(
            frame, "  Enter environment variable name (e.g. MY_GATEWAY_KEY):",
            "  Env var: ", p.input);
      }
      break;
    case ProviderOverlayMode::kAddConfirmHttp:
      frame.Row(t.Bold(t.Fg(ThemeToken::kWarning,
                            "  Warning: non-loopback plaintext http://")));
      frame.Row(
          t.Fg(ThemeToken::kText,
               "  Endpoint: " + SanitizeUntrustedOneLine(p.draft.base_url)));
      frame.Muted(
          "  Requests and credentials will be sent unencrypted over the "
          "network.");
      frame.Row(t.Fg(ThemeToken::kWarning,
                     "  Press Enter or y to allow insecure http://, or Esc / n "
                     "to edit URL."));
      break;
    case ProviderOverlayMode::kProbing:
      frame.Row(t.Fg(ThemeToken::kAccent,
                     "  " + SanitizeUntrustedOneLine(p.probing_message.empty()
                                                         ? "Probing /models..."
                                                         : p.probing_message)));
      break;
  }
  if (p.mode != ProviderOverlayMode::kProbing)
    frame.StatusBanner(p.status_banner, p.status_color);

  frame.Footer(FormatProviderFooter(p, ctx.kb));
  return frame.Finish();
}

OverlayKeyStep SubmitProviderDraft(ProviderOverlay& p) {
  p.target_provider = p.draft.name;
  ProviderAddDraft submit = p.draft;
  WipeSecretString(p.draft.api_key);
  SetProviderBanner(p);
  return IntentStep(ProviderAddIntent{std::move(submit)});
}

std::size_t ProtoIdx(pike::ai::ProviderProtocol pr) {
  return FindIndexIf(
             kProtocolChoices.size(),
             [&](std::size_t i) { return kProtocolChoices[i].protocol == pr; })
      .value_or(0);
}

std::size_t AuthIdx(pike::ai::ProviderAuthMode am) {
  return FindIndexIf(
             kAuthModeChoices.size(),
             [&](std::size_t i) { return kAuthModeChoices[i].mode == am; })
      .value_or(0);
}

std::optional<OverlayKeyStep> HandleProviderAddKey(ProviderOverlay& p,
                                                   const OverlayKeyCtx& ctx,
                                                   bool cancel, bool confirm) {
  auto set_err = [&](std::string msg) {
    SetProviderBanner(p, std::move(msg), ThemeToken::kError);
    return HandledStep(/*needs_render=*/true);
  };
  auto go = [&](ProviderOverlayMode mode) {
    SetProviderBanner(p);
    p.mode = mode;
    return HandledStep(/*needs_render=*/true);
  };
  auto handle_text = [&](TextInputState& field, auto on_back,
                         auto on_confirm) -> OverlayKeyStep {
    if (cancel) return on_back();
    if (confirm) return on_confirm(std::string{pike::TrimAscii(field.value)});
    if (HandleTextInputKey(field, ctx.event, ctx.key_id, ctx.kb,
                           {.allow_ctrl_u = true,
                            .allow_ctrl_w = true,
                            .allow_paste = true})) {
      SetProviderBanner(p);
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  };
  auto handle_choices = [&](std::size_t count, auto on_back,
                            auto on_confirm) -> OverlayKeyStep {
    if (cancel) return on_back();
    if (FilteredListState tmp{.index = p.sub_index};
        HandleListNavKey(tmp, ctx.key_id, ctx.kb, count)) {
      p.sub_index = tmp.index;
      SetProviderBanner(p);
      return HandledStep(/*needs_render=*/true);
    }
    if (confirm && p.sub_index < count) return on_confirm(p.sub_index);
    return HandledStep();
  };
  switch (p.mode) {
    case ProviderOverlayMode::kAddName:
      return handle_text(
          p.input,
          [&]() {
            p.input.Clear();
            return go(ProviderOverlayMode::kList);
          },
          [&](const std::string& name) {
            if (const auto st = pike::ai::ValidateProviderName(name); !st)
              return set_err(st.error().message);
            p.draft.name = name;
            p.input.value = p.draft.base_url;
            return go(ProviderOverlayMode::kAddUrl);
          });
    case ProviderOverlayMode::kAddUrl:
      return handle_text(
          p.input,
          [&]() {
            p.input.value = p.draft.name;
            return go(ProviderOverlayMode::kAddName);
          },
          [&](const std::string& raw) {
            if (const auto s = pike::ai::ValidateAndNormalizeUrl(raw, false)) {
              p.draft.base_url = s->normalized_url;
              p.draft.is_loopback = s->is_loopback;
              p.draft.needs_http_confirm = p.draft.allow_insecure_http = false;
            } else if (const auto r =
                           pike::ai::ValidateAndNormalizeUrl(raw, true);
                       r && r->is_insecure_http) {
              p.draft.base_url = r->normalized_url;
              p.draft.is_loopback = p.draft.allow_insecure_http = false;
              p.draft.needs_http_confirm = true;
            } else {
              return set_err(s.error().message);
            }
            p.draft.protocol =
                pike::ai::InferDefaultProtocol(p.draft.name, p.draft.base_url);
            p.sub_index = ProtoIdx(p.draft.protocol);
            return go(ProviderOverlayMode::kAddProtocol);
          });
    case ProviderOverlayMode::kAddProtocol:
      return handle_choices(
          kProtocolChoices.size(),
          [&]() {
            p.input.value = p.draft.base_url;
            return go(ProviderOverlayMode::kAddUrl);
          },
          [&](std::size_t idx) {
            p.draft.protocol = kProtocolChoices[idx].protocol;
            p.sub_index = AuthIdx(p.draft.auth_mode);
            return go(ProviderOverlayMode::kAddAuthMode);
          });
    case ProviderOverlayMode::kAddAuthMode:
      return handle_choices(
          kAuthModeChoices.size(),
          [&]() {
            p.sub_index = ProtoIdx(p.draft.protocol);
            return go(ProviderOverlayMode::kAddProtocol);
          },
          [&](std::size_t idx) {
            const auto chosen = kAuthModeChoices[idx].mode;
            if (chosen == pike::ai::ProviderAuthMode::kNoAuth &&
                !p.draft.is_loopback) {
              return set_err(
                  "Loopback no-auth is only supported for localhost, "
                  "127.0.0.1, or [::1]");
            }
            p.draft.auth_mode = chosen;
            if (chosen == pike::ai::ProviderAuthMode::kStoredKey) {
              p.secret.Wipe();
              return go(ProviderOverlayMode::kAddAuthValue);
            }
            if (chosen == pike::ai::ProviderAuthMode::kEnvVar) {
              p.input.value = p.draft.api_key_env;
              return go(ProviderOverlayMode::kAddAuthValue);
            }
            p.secret.Wipe();
            p.draft.api_key_env.clear();
            return SubmitProviderDraft(p);
          });
    case ProviderOverlayMode::kAddAuthValue: {
      const bool stored =
          p.draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey;
      return handle_text(
          stored ? p.secret : p.input,
          [&]() {
            p.secret.Wipe();
            p.sub_index = AuthIdx(p.draft.auth_mode);
            return go(ProviderOverlayMode::kAddAuthMode);
          },
          [&](const std::string& val) {
            if (stored) {
              if (val.empty()) return set_err("API key must not be empty");
              p.draft.api_key = val;
              p.draft.api_key_env.clear();
              p.secret.Wipe();
            } else {
              if (const auto st = pike::ai::ValidateEnvVarName(val); !st)
                return set_err(st.error().message);
              p.draft.api_key_env = val;
              WipeSecretString(p.draft.api_key);
            }
            if (p.draft.needs_http_confirm)
              return go(ProviderOverlayMode::kAddConfirmHttp);
            return SubmitProviderDraft(p);
          });
    }
    case ProviderOverlayMode::kAddConfirmHttp:
      if (cancel || IsPlainText(ctx.event, "n") ||
          IsPlainText(ctx.event, "N")) {
        WipeSecretString(p.draft.api_key);
        p.input.value = p.draft.base_url;
        return go(ProviderOverlayMode::kAddUrl);
      }
      if (confirm || IsPlainText(ctx.event, "y") ||
          IsPlainText(ctx.event, "Y")) {
        p.draft.allow_insecure_http = true;
        return SubmitProviderDraft(p);
      }
      return HandledStep();
    default:
      return std::nullopt;
  }
}

OverlayKeyStep GoProviderMode(ProviderOverlay& p, ProviderOverlayMode mode) {
  SetProviderBanner(p);
  p.mode = mode;
  return HandledStep(/*needs_render=*/true);
}

bool NavProviderIndex(std::size_t& idx, std::size_t count,
                      const OverlayKeyCtx& ctx) {
  FilteredListState tmp{.index = idx};
  if (!HandleListNavKey(tmp, ctx.key_id, ctx.kb, count)) return false;
  idx = tmp.index;
  return true;
}

OverlayKeyStep SelectProviderListEntry(ProviderOverlay& p,
                                       const ProviderOverlayEntry& e) {
  if (e.is_add_custom) {
    WipeProviderSecrets(p);
    p.draft = {};
    p.input.Clear();
    return GoProviderMode(p, ProviderOverlayMode::kAddName);
  }
  p.target_provider = e.status.name;
  p.actions = BuildProviderActions(e);
  p.sub_index = 0;
  if (e.status.ready || e.status.configured || !e.status.is_preset) {
    return GoProviderMode(p, ProviderOverlayMode::kActions);
  }
  if (const auto* oauth = pike::ai::FindBuiltinOAuthProvider(e.status.name)) {
    if (!oauth->supports_api_key) {
      const bool dev =
          oauth->default_flow == pike::ai::OAuthFlowKind::kDeviceCode;
      BeginProviderOAuth(p, dev, ProviderOverlayMode::kList,
                         /*direct_entry=*/false);
      return IntentStep(
          ProviderOAuthStartIntent{.name = e.status.name, .device_code = dev});
    }
    p.auth_choices = BuildProviderAuthChoices(e.status.name);
    p.auth_method_back_mode = ProviderOverlayMode::kList;
    p.auth_method_direct_entry = false;
    return GoProviderMode(p, ProviderOverlayMode::kAuthMethod);
  }
  p.secret.Wipe();
  p.api_key_direct_entry = false;
  p.api_key_back_mode = ProviderOverlayMode::kList;
  return GoProviderMode(p, ProviderOverlayMode::kApiKeyInput);
}

OverlayKeyStep HandleProviderListKey(ProviderOverlay& p,
                                     const OverlayKeyCtx& ctx, bool confirm) {
  if (ctx.event.IsCtrl('r')) {
    return IntentStep(
        ProviderCommandIntent{.op = ProviderCommandIntent::Op::kReload});
  }
  if (ctx.event.IsCtrl('t') && p.list.index < p.visible_indices.size()) {
    const auto& e = p.entries[p.visible_indices[p.list.index]];
    if (!e.is_add_custom) {
      return IntentStep(ProviderCommandIntent{
          .op = ProviderCommandIntent::Op::kTest, .name = e.status.name});
    }
    return HandledStep();
  }
  if (confirm && p.list.index < p.visible_indices.size()) {
    return SelectProviderListEntry(p,
                                   p.entries[p.visible_indices[p.list.index]]);
  }
  return DispatchStandardListKeys(p.list, ctx, p.visible_indices.size(), [&]() {
    SetProviderBanner(p);
    RebuildProviderVisible(p);
    p.list.index = 0;
  });
}

OverlayKeyStep HandleProviderOAuthKey(ProviderOverlay& p,
                                      const OverlayKeyCtx& ctx, bool cancel,
                                      bool confirm) {
  if (ctx.event.IsCtrl('c')) {
    p.oauth.Clear();
    SetProviderBanner(p);
    return IntentStep(ProviderOAuthCancelIntent{}, /*close=*/true);
  }
  if (cancel) {
    const bool direct = p.oauth.direct_entry;
    const ProviderOverlayMode back = p.oauth.back_mode;
    p.oauth.Clear();
    SetProviderBanner(p);
    if (!direct) p.mode = back;
    return IntentStep(ProviderOAuthCancelIntent{}, /*close=*/direct);
  }
  if (p.oauth.is_device_code || p.oauth.exchanging ||
      p.oauth.authorize_url.empty()) {
    return HandledStep();
  }
  if (confirm) {
    std::string raw{pike::TrimAscii(p.oauth.manual_input.value)};
    if (raw.empty()) {
      SetProviderBanner(p, "Paste the redirect URL or authorization code",
                        ThemeToken::kError);
      return HandledStep(/*needs_render=*/true);
    }
    SetProviderBanner(p);
    return IntentStep(ProviderOAuthManualInputIntent{std::move(raw)});
  }
  if (HandleTextInputKey(
          p.oauth.manual_input, ctx.event, ctx.key_id, ctx.kb,
          {.allow_ctrl_u = true, .allow_ctrl_w = true, .allow_paste = true})) {
    SetProviderBanner(p);
    return HandledStep(/*needs_render=*/true);
  }
  return HandledStep();
}

OverlayKeyStep HandleProviderAuthMethodKey(ProviderOverlay& p,
                                           const OverlayKeyCtx& ctx,
                                           bool cancel, bool confirm) {
  if (cancel) {
    if (p.auth_method_direct_entry) {
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    }
    return GoProviderMode(p, p.auth_method_back_mode);
  }
  if (NavProviderIndex(p.sub_index, p.auth_choices.size(), ctx)) {
    SetProviderBanner(p);
    return HandledStep(/*needs_render=*/true);
  }
  if (!confirm || p.sub_index >= p.auth_choices.size()) return HandledStep();
  SetProviderBanner(p);
  const std::string target = p.target_provider;
  switch (p.auth_choices[p.sub_index].kind) {
    case ProviderAuthChoiceKind::kOAuthBrowser:
      BeginProviderOAuth(p, /*device_code=*/false,
                         ProviderOverlayMode::kAuthMethod,
                         /*direct_entry=*/false);
      return IntentStep(
          ProviderOAuthStartIntent{.name = target, .device_code = false});
    case ProviderAuthChoiceKind::kOAuthDeviceCode:
      BeginProviderOAuth(p, /*device_code=*/true,
                         ProviderOverlayMode::kAuthMethod,
                         /*direct_entry=*/false);
      return IntentStep(
          ProviderOAuthStartIntent{.name = target, .device_code = true});
    case ProviderAuthChoiceKind::kApiKey:
      p.secret.Wipe();
      p.api_key_direct_entry = false;
      p.api_key_back_mode = ProviderOverlayMode::kAuthMethod;
      return GoProviderMode(p, ProviderOverlayMode::kApiKeyInput);
  }
  return HandledStep();
}

OverlayKeyStep HandleProviderActionsKey(ProviderOverlay& p,
                                        const OverlayKeyCtx& ctx, bool cancel,
                                        bool confirm) {
  if (cancel) return GoProviderMode(p, ProviderOverlayMode::kList);
  if (NavProviderIndex(p.sub_index, p.actions.size(), ctx)) {
    SetProviderBanner(p);
    return HandledStep(/*needs_render=*/true);
  }
  if (!confirm || p.sub_index >= p.actions.size()) return HandledStep();
  SetProviderBanner(p);
  const std::string target = p.target_provider;
  switch (p.actions[p.sub_index].kind) {
    case ProviderActionKind::kOAuthLogin:
      BeginProviderOAuth(p, /*device_code=*/false,
                         ProviderOverlayMode::kActions, /*direct_entry=*/false);
      return IntentStep(
          ProviderOAuthStartIntent{.name = target, .device_code = false});
    case ProviderActionKind::kOAuthDeviceCode:
      BeginProviderOAuth(p, /*device_code=*/true, ProviderOverlayMode::kActions,
                         /*direct_entry=*/false);
      return IntentStep(
          ProviderOAuthStartIntent{.name = target, .device_code = true});
    case ProviderActionKind::kSetApiKey:
      p.secret.Wipe();
      p.api_key_direct_entry = false;
      p.api_key_back_mode = ProviderOverlayMode::kActions;
      return GoProviderMode(p, ProviderOverlayMode::kApiKeyInput);
    case ProviderActionKind::kTestConnection:
      return IntentStep(ProviderCommandIntent{
          .op = ProviderCommandIntent::Op::kTest, .name = target});
    case ProviderActionKind::kLogoutKey:
      return IntentStep(ProviderCommandIntent{
          .op = ProviderCommandIntent::Op::kLogout, .name = target});
    case ProviderActionKind::kRemoveProvider:
      return IntentStep(ProviderCommandIntent{
          .op = ProviderCommandIntent::Op::kRemove, .name = target});
  }
  return HandledStep();
}

OverlayKeyStep HandleProviderApiKeyInputKey(ProviderOverlay& p,
                                            const OverlayKeyCtx& ctx,
                                            bool cancel, bool confirm) {
  if (cancel) {
    p.secret.Wipe();
    if (p.api_key_direct_entry) {
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    }
    return GoProviderMode(p, p.api_key_back_mode);
  }
  if (confirm) {
    std::string key{pike::TrimAscii(p.secret.value)};
    if (key.empty()) {
      SetProviderBanner(p, "API key must not be empty", ThemeToken::kError);
      return HandledStep(/*needs_render=*/true);
    }
    std::string target = p.target_provider;
    p.secret.Wipe();
    SetProviderBanner(p);
    return IntentStep(ProviderLoginIntent{std::move(target), std::move(key)});
  }
  if (HandleTextInputKey(
          p.secret, ctx.event, ctx.key_id, ctx.kb,
          {.allow_ctrl_u = true, .allow_ctrl_w = true, .allow_paste = true})) {
    SetProviderBanner(p);
    return HandledStep(/*needs_render=*/true);
  }
  return HandledStep();
}

OverlayKeyStep HandleOverlayKey(ProviderOverlay& p, const OverlayKeyCtx& ctx) {
  const bool cancel = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  if (p.mode == ProviderOverlayMode::kList) {
    return HandleProviderListKey(p, ctx, confirm);
  }
  if (p.mode == ProviderOverlayMode::kLogoutList) {
    if (confirm && p.list.index < p.visible_indices.size()) {
      const auto& e = p.entries[p.visible_indices[p.list.index]];
      return IntentStep(
          ProviderCommandIntent{.op = ProviderCommandIntent::Op::kLogout,
                                .name = e.status.name},
          /*close=*/true);
    }
    return DispatchStandardListKeys(p.list, ctx, p.visible_indices.size(),
                                    [&]() {
                                      SetProviderBanner(p);
                                      RebuildProviderVisible(p);
                                      p.list.index = 0;
                                    });
  }
  if (p.mode == ProviderOverlayMode::kOAuthFlow) {
    return HandleProviderOAuthKey(p, ctx, cancel, confirm);
  }
  if (ctx.event.IsCtrl('c')) {
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  if (auto step = HandleProviderAddKey(p, ctx, cancel, confirm)) {
    return std::move(*step);
  }
  switch (p.mode) {
    case ProviderOverlayMode::kProbing:
      return cancel ? HandledStep(/*needs_render=*/true, /*close=*/true)
                    : HandledStep();
    case ProviderOverlayMode::kAuthMethod:
      return HandleProviderAuthMethodKey(p, ctx, cancel, confirm);
    case ProviderOverlayMode::kActions:
      return HandleProviderActionsKey(p, ctx, cancel, confirm);
    case ProviderOverlayMode::kApiKeyInput:
      return HandleProviderApiKeyInputKey(p, ctx, cancel, confirm);
    default:
      return HandledStep();
  }
}

}  // namespace

// ---- OverlayEngine Queries, Openers, Refreshers & Dispatch ----------------

OverlayKind OverlayEngine::ActiveKind() const noexcept {
  return std::visit(
      [](const auto& state) noexcept -> OverlayKind {
        using T = std::decay_t<decltype(state)>;
        if constexpr (std::is_same_v<T, std::monostate>)
          return OverlayKind::kNone;
        else if constexpr (std::is_same_v<T, CompletionOverlay>)
          return OverlayKind::kCompletion;
        else if constexpr (std::is_same_v<T, HotkeysOverlay>)
          return OverlayKind::kHotkeys;
        else if constexpr (std::is_same_v<T, SimpleSelectorOverlay>)
          return OverlayKind::kSimpleSelector;
        else if constexpr (std::is_same_v<T, SettingsOverlay>)
          return OverlayKind::kSettings;
        else if constexpr (std::is_same_v<T, ModelOverlay>)
          return OverlayKind::kModel;
        else if constexpr (std::is_same_v<T, ScopedModelsOverlay>)
          return OverlayKind::kScopedModels;
        else if constexpr (std::is_same_v<T, ThinkingOverlay>)
          return OverlayKind::kThinking;
        else if constexpr (std::is_same_v<T, McpOverlay>)
          return OverlayKind::kMcp;
        else if constexpr (std::is_same_v<T, ProviderOverlay>)
          return OverlayKind::kProvider;
        else if constexpr (std::is_same_v<T, SessionOverlay>)
          return OverlayKind::kSession;
        else if constexpr (std::is_same_v<T, TreeOverlay>)
          return OverlayKind::kTree;
      },
      active_);
}

bool OverlayEngine::NeedsQuietFocus() const noexcept {
  if (std::holds_alternative<SimpleSelectorOverlay>(active_)) return true;
  if (const auto* provider = std::get_if<ProviderOverlay>(&active_))
    return provider->mode == ProviderOverlayMode::kAddConfirmHttp;
  if (const auto* session = std::get_if<SessionOverlay>(&active_))
    return !session->pending_delete_path.empty();
  if (const auto* tree = std::get_if<TreeOverlay>(&active_))
    return tree->sub_mode == TreeOverlay::SubMode::kSummaryChoice;
  return false;
}

bool OverlayEngine::IsProviderListActive() const noexcept {
  const auto* p = std::get_if<ProviderOverlay>(&active_);
  return p != nullptr && (p->mode == ProviderOverlayMode::kList ||
                          p->mode == ProviderOverlayMode::kLogoutList);
}

std::optional<bool> OverlayEngine::SessionOverlayAllDirs() const noexcept {
  const auto* s = std::get_if<SessionOverlay>(&active_);
  return s != nullptr ? std::optional<bool>{s->all_dirs} : std::nullopt;
}

void OverlayEngine::OpenSimpleSelector(SimpleSelectorKind kind,
                                       std::vector<SelectorItem> items,
                                       std::string prompt) {
  auto& s = active_.emplace<SimpleSelectorOverlay>();
  s.kind = kind;
  s.prompt = std::move(prompt);
  s.items = std::move(items);
}

void OverlayEngine::OpenHotkeys(std::vector<std::string> lines) {
  active_.emplace<HotkeysOverlay>().lines = std::move(lines);
}

void OverlayEngine::OpenCompletion(CompletionRequest request,
                                   std::vector<CompletionItem> items) {
  std::size_t prev = 0;
  bool same = false;
  if (auto* cur = std::get_if<CompletionOverlay>(&active_)) {
    same = request.kind == cur->request.kind &&
           request.token == cur->request.token &&
           request.replace_begin == cur->request.replace_begin;
    prev = cur->index;
  }
  auto& c = active_.emplace<CompletionOverlay>();
  c.request = std::move(request);
  c.items = std::move(items);
  c.index = (same && prev < c.items.size()) ? prev : 0;
}

void OverlayEngine::OpenSettings(SettingsOverlayInit init) {
  auto& s = active_.emplace<SettingsOverlay>();
  s.items = std::move(init.items);
  s.available_themes = std::move(init.available_themes);
  s.available_models = std::move(init.available_models);
  s.current_provider = std::move(init.current_provider);
  s.current_model_id = std::move(init.current_model_id);
  s.default_provider = std::move(init.default_provider);
  s.default_model_id = std::move(init.default_model_id);
  s.global_default_thinking = std::move(init.global_default_thinking);
  s.model_thinking_levels = std::move(init.model_thinking_levels);
  s.terminal_appearance = init.terminal_appearance;
}

void OverlayEngine::RefreshSettings(
    std::vector<SettingsItemSpec> items,
    std::map<std::string, std::string> model_thinking_levels,
    std::string global_default_thinking) {
  if (auto* s = std::get_if<SettingsOverlay>(&active_)) {
    s->items = std::move(items);
    s->model_thinking_levels = std::move(model_thinking_levels);
    s->global_default_thinking = std::move(global_default_thinking);
    s->main.Clamp(FilterSettingsItems(s->items, s->main.filter.value).size());
  }
}

void OverlayEngine::OpenModel(ModelOverlayInit init) {
  auto& m = active_.emplace<ModelOverlay>();
  m.all_models = std::move(init.all_models);
  m.scoped_models = std::move(init.scoped_models);
  m.current_provider = std::move(init.current_provider);
  m.current_model_id = std::move(init.current_model_id);
  m.default_provider = std::move(init.default_provider);
  m.default_model_id = std::move(init.default_model_id);
  PrepareModelOverlay(m, /*auto_scope=*/true,
                      std::pair{m.current_provider, m.current_model_id});
}

void OverlayEngine::RefreshModel(std::vector<pike::ai::ModelInfo> all_models,
                                 std::vector<pike::ai::ModelInfo> scoped_models,
                                 std::string refresh_status,
                                 bool refresh_success,
                                 std::string error_message) {
  auto* m = std::get_if<ModelOverlay>(&active_);
  if (m == nullptr) return;
  std::optional<std::pair<std::string, std::string>> prev;
  if (const auto& list = ActiveModelList(*m);
      m->list.index < m->visible_indices.size() &&
      m->visible_indices[m->list.index] < list.size()) {
    const auto& cur = list[m->visible_indices[m->list.index]];
    prev = {cur.provider, cur.id};
  }
  m->all_models = std::move(all_models);
  m->scoped_models = std::move(scoped_models);
  m->refresh_status = std::move(refresh_status);
  m->refresh_success = refresh_success;
  m->error_message = std::move(error_message);
  PrepareModelOverlay(*m, /*auto_scope=*/false, prev);
}

void OverlayEngine::OpenScopedModels(ScopedModelsOverlayInit init) {
  auto& s = active_.emplace<ScopedModelsOverlay>();
  s.all_models = std::move(init.all_models);
  s.enabled_ids = std::move(init.enabled_ids);
  RebuildScopedItems(s);
}

void OverlayEngine::RefreshScopedModels(
    std::vector<pike::ai::ModelInfo> all_models, std::string refresh_status,
    ThemeToken refresh_color) {
  auto* s = std::get_if<ScopedModelsOverlay>(&active_);
  if (s == nullptr) return;
  const std::string focused =
      s->list.index < s->items.size() ? s->items[s->list.index].full_id : "";
  s->all_models = std::move(all_models);
  s->refresh_status = std::move(refresh_status);
  s->refresh_color = refresh_color;
  RebuildScopedItems(*s);
  if (!focused.empty()) {
    if (const auto pos = FindIndexIf(s->items.size(), [&](std::size_t i) {
          return s->items[i].full_id == focused;
        })) {
      s->list.index = *pos;
    }
  }
}

void OverlayEngine::OpenThinking(ThinkingOverlayInit init) {
  auto& t = active_.emplace<ThinkingOverlay>();
  t.levels = std::move(init.levels);
  t.current_level = std::move(init.current_level);
  t.default_level = std::move(init.default_level);
  t.visible_indices.resize(t.levels.size());
  for (std::size_t i = 0; i < t.levels.size(); ++i) {
    t.visible_indices[i] = i;
    if (pike::ai::ThinkingLevelName(t.levels[i]) == t.current_level)
      t.list.index = i;
  }
}

void OverlayEngine::OpenMcp(
    std::vector<pike::tools::McpServerSnapshot> servers) {
  auto& m = active_.emplace<McpOverlay>();
  m.servers = std::move(servers);
  RebuildMcpVisible(m);
}

void OverlayEngine::RefreshMcp(
    std::vector<pike::tools::McpServerSnapshot> servers) {
  if (auto* m = std::get_if<McpOverlay>(&active_)) {
    m->servers = std::move(servers);
    RebuildMcpVisible(*m);
  }
}

std::optional<ProviderOAuthStartIntent> OverlayEngine::OpenLogin(
    std::vector<ProviderOverlayEntry> entries, std::string initial_query) {
  auto& p = active_.emplace<ProviderOverlay>();
  p.entries = std::move(entries);
  const std::string query{pike::TrimAscii(initial_query)};
  if (!query.empty()) {
    const std::string lower_q = pike::ToLowerAscii(query);
    std::optional<std::size_t> direct_pos =
        FindIndexIf(p.entries.size(), [&](std::size_t i) {
          return !p.entries[i].is_add_custom &&
                 pike::ToLowerAscii(p.entries[i].status.name) == lower_q;
        });
    if (!direct_pos) {
      std::vector<std::size_t> fuzzy_real;
      bool matches_add = false;
      for (std::size_t i = 0; i < p.entries.size(); ++i) {
        if (p.entries[i].is_add_custom) {
          if (FuzzyMatch(query, ProviderSearchText(p.entries[i])).matches) {
            matches_add = true;
          }
          continue;
        }
        if (FuzzyMatch(query, p.entries[i].status.name).matches) {
          fuzzy_real.push_back(i);
        }
      }
      if (fuzzy_real.size() == 1 && !matches_add) {
        direct_pos = fuzzy_real.front();
      }
    }
    if (direct_pos) {
      const auto& target = p.entries[*direct_pos];
      RebuildProviderVisible(p, target.status.name);
      p.target_provider = target.status.name;
      p.actions = BuildProviderActions(target);
      if (const auto* oauth =
              pike::ai::FindBuiltinOAuthProvider(target.status.name)) {
        if (!oauth->supports_api_key) {
          const bool dev =
              oauth->default_flow == pike::ai::OAuthFlowKind::kDeviceCode;
          BeginProviderOAuth(p, dev, ProviderOverlayMode::kList,
                             /*direct_entry=*/true);
          return ProviderOAuthStartIntent{.name = target.status.name,
                                          .device_code = dev};
        }
        p.auth_choices = BuildProviderAuthChoices(target.status.name);
        p.auth_method_direct_entry = true;
        p.auth_method_back_mode = ProviderOverlayMode::kList;
        p.sub_index = 0;
        p.mode = ProviderOverlayMode::kAuthMethod;
        return std::nullopt;
      }
      p.api_key_direct_entry = true;
      p.api_key_back_mode = ProviderOverlayMode::kList;
      p.mode = ProviderOverlayMode::kApiKeyInput;
      return std::nullopt;
    }
    p.list.filter.value = query;
  }
  RebuildProviderVisible(p);
  return std::nullopt;
}

void OverlayEngine::OpenLogout(std::vector<ProviderOverlayEntry> entries) {
  auto& p = active_.emplace<ProviderOverlay>();
  p.mode = ProviderOverlayMode::kLogoutList;
  p.entries = std::move(entries);
  RebuildProviderVisible(p);
}

void OverlayEngine::RefreshProvider(std::vector<ProviderOverlayEntry> entries,
                                    std::string status_banner,
                                    ThemeToken status_color,
                                    bool return_to_list) {
  auto* p = std::get_if<ProviderOverlay>(&active_);
  if (p == nullptr) return;
  const bool was_logout = p->mode == ProviderOverlayMode::kLogoutList;
  bool prev_add = false;
  std::string prev_name;
  if (p->list.index < p->visible_indices.size() &&
      p->visible_indices[p->list.index] < p->entries.size()) {
    const auto& cur = p->entries[p->visible_indices[p->list.index]];
    prev_add = cur.is_add_custom;
    prev_name = cur.status.name;
  }
  if (was_logout && !return_to_list) {
    std::vector<ProviderOverlayEntry> stored;
    for (auto& e : entries) {
      if (HasStoredProviderCred(e)) stored.push_back(std::move(e));
    }
    if (stored.empty()) {
      Close();
      return;
    }
    p->entries = std::move(stored);
  } else {
    p->entries = std::move(entries);
  }
  if (!status_banner.empty())
    SetProviderBanner(*p, std::move(status_banner), status_color);
  if (return_to_list) {
    WipeProviderSecrets(*p);
    p->oauth.Clear();
    p->input.Clear();
    p->list.filter.Clear();
    p->probing_message.clear();
    p->api_key_direct_entry = false;
    p->auth_method_direct_entry = false;
    p->mode = ProviderOverlayMode::kList;
    if (!p->target_provider.empty() &&
        FindProviderEntry(p->entries, p->target_provider) != nullptr) {
      prev_add = false;
      prev_name = p->target_provider;
    }
  } else if (p->mode == ProviderOverlayMode::kActions) {
    if (const auto* e = FindProviderEntry(p->entries, p->target_provider)) {
      p->actions = BuildProviderActions(*e);
      p->sub_index = p->actions.empty()
                         ? 0
                         : std::min(p->sub_index, p->actions.size() - 1);
    } else {
      p->list.filter.Clear();
      p->mode = ProviderOverlayMode::kList;
    }
  }
  RebuildProviderVisible(*p, prev_name, prev_add);
}

void OverlayEngine::SetProviderOAuthAuthorizeUrl(std::string authorize_url,
                                                 std::string redirect_uri) {
  auto* p = std::get_if<ProviderOverlay>(&active_);
  if (p == nullptr || p->mode != ProviderOverlayMode::kOAuthFlow) return;
  p->oauth.authorize_url = std::move(authorize_url);
  p->oauth.redirect_uri = std::move(redirect_uri);
  p->oauth.status_text = p->oauth.redirect_uri.empty()
                             ? "Waiting for authorization code..."
                             : ("Waiting for browser callback on " +
                                p->oauth.redirect_uri + "...");
}

void OverlayEngine::SetProviderOAuthDeviceCode(std::string verification_uri,
                                               std::string user_code) {
  auto* p = std::get_if<ProviderOverlay>(&active_);
  if (p == nullptr || p->mode != ProviderOverlayMode::kOAuthFlow) return;
  p->oauth.verification_uri = std::move(verification_uri);
  p->oauth.user_code = std::move(user_code);
  p->oauth.status_text = "Waiting for authorization...";
}

void OverlayEngine::SetProviderOAuthStatus(std::string status,
                                           bool exchanging) {
  auto* p = std::get_if<ProviderOverlay>(&active_);
  if (p == nullptr || p->mode != ProviderOverlayMode::kOAuthFlow) return;
  p->oauth.status_text = std::move(status);
  p->oauth.exchanging = exchanging;
  if (exchanging) p->oauth.manual_input.Wipe();
}

void OverlayEngine::ClearProviderOAuthManualInput() noexcept {
  if (auto* p = std::get_if<ProviderOverlay>(&active_)) {
    p->oauth.manual_input.Wipe();
  }
}

void OverlayEngine::FailProviderOAuth(std::string error_message) {
  auto* p = std::get_if<ProviderOverlay>(&active_);
  if (p == nullptr) return;
  const ProviderOverlayMode fallback =
      p->oauth.direct_entry ? ProviderOverlayMode::kList : p->oauth.back_mode;
  p->oauth.Clear();
  p->probing_message.clear();
  SetProviderBanner(*p, std::move(error_message), ThemeToken::kError);
  p->mode = fallback;
}

void OverlayEngine::SetProviderProbing(std::string message) {
  if (auto* p = std::get_if<ProviderOverlay>(&active_)) {
    p->mode = ProviderOverlayMode::kProbing;
    p->probing_message = std::move(message);
    SetProviderBanner(*p);
  }
}

void OverlayEngine::SetProviderError(
    std::string error_message,
    std::optional<ProviderOverlayMode> fallback_mode) {
  if (auto* p = std::get_if<ProviderOverlay>(&active_)) {
    p->probing_message.clear();
    SetProviderBanner(*p, std::move(error_message), ThemeToken::kError);
    if (fallback_mode) p->mode = *fallback_mode;
  }
}

std::optional<OverlaySpec> OverlayEngine::BuildModalOverlay(
    const pike::session::ReadModelBase& base, const Theme& theme,
    int screen_width, int screen_height, const KeybindingsManager* keybindings,
    bool hyperlinks_enabled) {
  if (!IsModalOpen()) return std::nullopt;
  const OverlayRenderCtx ctx{
      base,       theme, screen_width, screen_height, hyperlinks_enabled,
      keybindings};
  return std::visit(
      [&](auto& state) -> std::optional<OverlaySpec> {
        using T = std::decay_t<decltype(state)>;
        if constexpr (std::is_same_v<T, std::monostate> ||
                      std::is_same_v<T, CompletionOverlay>) {
          return std::nullopt;
        } else {
          return RenderOverlay(state, ctx);
        }
      },
      active_);
}

void OverlayEngine::AppendCompletionDock(std::vector<std::string>& dock,
                                         const Theme& theme, int width,
                                         int rows, int visible_lines) const {
  const auto* c = std::get_if<CompletionOverlay>(&active_);
  if (c == nullptr || c->items.empty()) return;
  const std::string_view header = [&]() -> std::string_view {
    switch (c->request.kind) {
      case CompletionRequest::Kind::kSlashCommand:
        return "commands";
      case CompletionRequest::Kind::kSkill:
        return "skills";
      case CompletionRequest::Kind::kFilePath:
        return "paths";
    }
    return "paths";
  }();
  dock.push_back(TruncateToWidth(
      theme.Bold(header) + theme.Dim("  (up/down, Enter, Esc)"), width));
  const int list_rows = std::min(std::max(1, autocomplete_max_visible_),
                                 std::max(1, rows - 5 - visible_lines));
  const auto [start, end] =
      ComputeWindow(static_cast<int>(c->items.size()), c->index, list_rows);
  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == c->index;
    const std::string fitted = PadToWidth(
        TruncateToWidth(
            Cursor(sel, theme) +
                Label(sel, c->items[static_cast<std::size_t>(i)].label, theme),
            width),
        width);
    dock.push_back(sel ? ApplySelectedBg(fitted, theme) : fitted);
  }
}

OverlayKeyResult OverlayEngine::HandleKey(
    const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& kb, const pike::session::ReadModelBase& base) {
  const OverlayKeyCtx ctx{event, key_id, kb, base, autocomplete_max_visible_};
  OverlayKeyStep step = std::visit(
      [&](auto& state) -> OverlayKeyStep {
        if constexpr (std::is_same_v<std::decay_t<decltype(state)>,
                                     std::monostate>) {
          return {};
        } else {
          return HandleOverlayKey(state, ctx);
        }
      },
      active_);
  if (step.close) Close();
  return {.handled = step.handled,
          .needs_render = step.needs_render,
          .transient_status = std::move(step.transient_status),
          .intent = std::move(step.intent)};
}

}  // namespace pike::tui::detail
