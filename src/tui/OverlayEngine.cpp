#include "OverlayEngine.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "TranscriptView.hpp"
#include "TuiController.hpp"
#include "Unicode.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/StringUtils.hpp"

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

std::string KeyLabel(const KeybindingsManager* kb, std::string_view action,
                     std::string_view fallback) {
  if (kb != nullptr) {
    for (const std::string& k : kb->KeysFor(action)) {
      if (!k.empty()) return k;
    }
  }
  return std::string{fallback};
}

std::string Cursor(bool sel, const Theme& t) {
  return sel ? t.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
}

std::string Label(bool sel, std::string_view text, const Theme& t,
                  bool dim = false) {
  return sel ? t.Bold(t.Fg(ThemeToken::kAccent, text))
             : t.Fg(dim ? ThemeToken::kDim : ThemeToken::kText, text);
}

std::string CheckMark(bool on, const Theme& t) {
  return on ? t.Fg(ThemeToken::kAccent, "✓ ") : std::string{"  "};
}

bool IsPlainText(const InputEvent& ev, std::string_view text) noexcept {
  return ev.key == Key::kText && !ev.ctrl && !ev.alt && ev.text == text;
}

bool ModelsMatch(const pike::ai::ModelInfo& m, std::string_view provider,
                 std::string_view id) {
  return m.id == id &&
         (provider.empty() || m.provider.empty() || m.provider == provider);
}

void SortModelsByPriority(std::vector<pike::ai::ModelInfo>& models,
                          std::string_view cur_prov, std::string_view cur_id,
                          std::string_view def_prov, std::string_view def_id) {
  std::stable_sort(
      models.begin(), models.end(),
      [&](const pike::ai::ModelInfo& a, const pike::ai::ModelInfo& b) {
        const bool ac = ModelsMatch(a, cur_prov, cur_id);
        const bool bc = ModelsMatch(b, cur_prov, cur_id);
        if (ac != bc) return ac;
        const bool ad = ModelsMatch(a, def_prov, def_id);
        const bool bd = ModelsMatch(b, def_prov, def_id);
        return ad != bd ? ad : a.provider < b.provider;
      });
}

std::string_view ThinkingDesc(pike::ai::ThinkingLevel level) noexcept {
  switch (level) {
    case pike::ai::ThinkingLevel::kOff:
      return "No reasoning";
    case pike::ai::ThinkingLevel::kMinimal:
      return "Very brief reasoning (~1k tokens)";
    case pike::ai::ThinkingLevel::kLow:
      return "Light reasoning (~2k tokens)";
    case pike::ai::ThinkingLevel::kMedium:
      return "Moderate reasoning (~8k tokens)";
    case pike::ai::ThinkingLevel::kHigh:
      return "Deep reasoning (~16k tokens)";
    case pike::ai::ThinkingLevel::kXHigh:
      return "Extra-high reasoning (~32k tokens)";
    case pike::ai::ThinkingLevel::kMax:
      return "Maximum reasoning";
  }
  return "";
}

template <typename MakeTextFn>
std::vector<std::size_t> FuzzyFilterIndices(std::size_t count,
                                            std::string_view query,
                                            const MakeTextFn& make_text) {
  std::vector<std::size_t> out;
  if (query.empty()) {
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) out.push_back(i);
    return out;
  }
  std::vector<std::pair<double, std::size_t>> matches;
  for (std::size_t i = 0; i < count; ++i) {
    if (const auto res = FuzzyMatch(query, make_text(i)); res.matches) {
      matches.emplace_back(res.score, i);
    }
  }
  std::stable_sort(matches.begin(), matches.end(),
                   [](auto a, auto b) { return a.first < b.first; });
  out.reserve(matches.size());
  for (const auto& [_, idx] : matches) out.push_back(idx);
  return out;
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
      const bool same = (pos - prev > 1) || IsWordChar(buf[prev]);
      if (same != word || (pos - prev == 1 && pike::IsAsciiSpace(buf[prev]))) {
        break;
      }
      pos = prev;
    }
  }
  buf.resize(pos);
  return true;
}

template <typename OnFilterFn>
void DispatchListKeys(FilteredListState& list, const OverlayKeyCtx& ctx,
                      std::size_t count, const OnFilterFn& on_filter,
                      bool esc_clears_filter = false) {
  switch (list.HandleStandardKeys(ctx.event, ctx.key_id, ctx.kb, count,
                                  esc_clears_filter)) {
    case ListKeyAction::kClose:
      ctx.engine.Close();
      ctx.controller.Render();
      break;
    case ListKeyAction::kFilterChanged:
      on_filter();
      [[fallthrough]];
    case ListKeyAction::kRedraw:
      ctx.controller.Render();
      break;
    case ListKeyAction::kUnhandled:
      break;
  }
}

}  // namespace

// ---- Shared Modal Primitives ----------------------------------------------

void WipeSecretString(std::string& secret) noexcept {
  for (char& ch : secret) ch = '\0';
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
  std::string s = left;
  s.reserve(static_cast<std::size_t>(box_w_) * 3 + 6);
  for (int i = 0; i < box_w_ - 2; ++i) s += "─";
  s += right;
  return theme_.Fg(ThemeToken::kBorderAccent, s);
}

void ModalFrame::Row(std::string_view content) {
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w_), inner_w_);
  lines_.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                   theme_.Fg(ThemeToken::kBorderAccent, " │"));
}

void ModalFrame::SelectedRow(std::string_view content) {
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w_), inner_w_);
  lines_.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
                   ApplySelectedBg(fitted, theme_) +
                   theme_.Fg(ThemeToken::kBorderAccent, " │"));
}

void ModalFrame::ItemRow(bool selected, std::string_view content) {
  selected ? SelectedRow(content) : Row(content);
}
void ModalFrame::Blank() { Row(""); }
void ModalFrame::Muted(std::string_view text) {
  Row(theme_.Fg(ThemeToken::kMuted, text));
}
void ModalFrame::Dim(std::string_view text) { Row(theme_.Dim(text)); }
void ModalFrame::StatusBanner(std::string_view text, ThemeToken color) {
  if (!text.empty())
    Row(theme_.Fg(color, "  " + SanitizeUntrustedOneLine(text)));
}
void ModalFrame::InputRow(std::string_view label, std::string_view value,
                          ThemeToken label_color) {
  Row(theme_.Fg(label_color, label) + theme_.Fg(ThemeToken::kText, value) +
      theme_.Fg(ThemeToken::kAccent, "_"));
}

void ModalFrame::WrappedBlock(std::string_view text, int max_lines,
                              ThemeToken color) {
  if (text.empty() || max_lines <= 0) return;
  const auto wrapped =
      WrapAnsiText(std::string{text}, std::max(8, inner_w_ - 2));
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
  for (const std::string& f : WrapAnsiText(std::string{text}, inner_w_)) {
    Row(raw_styled ? std::string_view{f} : std::string_view{theme_.Dim(f)});
  }
}

OverlaySpec ModalFrame::Finish() {
  lines_.push_back(BorderLine("└", "┘"));
  return {.lines = std::move(lines_), .width = box_w_, .max_height = max_h_};
}

std::string TextInputState::DisplayValue() const {
  if (!masked) return SanitizeUntrustedOneLine(value);
  const std::size_t n = CountCodepoints(value);
  std::string out;
  out.reserve(n * 3);
  for (std::size_t i = 0; i < n; ++i) out += "•";
  return out;
}

bool TextInputState::HandleKey(const InputEvent& event, std::string_view key_id,
                               const KeybindingsManager& kb,
                               TextInputOptions opts) {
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
      if (ch == '\r' || ch == '\n') continue;
      value.push_back(ch);
      changed = true;
    }
    return changed;
  }
  return false;
}

bool FilteredListState::HandleNavKey(std::string_view key_id,
                                     const KeybindingsManager& kb,
                                     std::size_t count,
                                     int page_step) noexcept {
  if (kb.MatchesKeyId(key_id, "tui.select.up")) {
    index = StepIndex(index, count, -1);
    return true;
  }
  if (kb.MatchesKeyId(key_id, "tui.select.down")) {
    index = StepIndex(index, count, 1);
    return true;
  }
  if (kb.MatchesKeyId(key_id, "tui.select.page_up")) {
    index = PageIndex(index, count, -1, page_step);
    return true;
  }
  if (kb.MatchesKeyId(key_id, "tui.select.page_down")) {
    index = PageIndex(index, count, 1, page_step);
    return true;
  }
  return false;
}

ListKeyAction FilteredListState::HandleStandardKeys(
    const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& kb, std::size_t count, bool esc_clears_filter,
    bool handle_ctrl_c, TextInputOptions input_opts) {
  const bool cancel = kb.MatchesKeyId(key_id, "tui.select.cancel");
  if ((handle_ctrl_c && event.IsCtrl('c')) || (cancel && esc_clears_filter)) {
    if (!filter.Empty()) {
      filter.Clear();
      index = 0;
      return ListKeyAction::kFilterChanged;
    }
    return ListKeyAction::kClose;
  }
  if (cancel) return ListKeyAction::kClose;
  if (HandleNavKey(key_id, kb, count)) return ListKeyAction::kRedraw;
  if (filter.HandleKey(event, key_id, kb, input_opts)) {
    return ListKeyAction::kFilterChanged;
  }
  return ListKeyAction::kUnhandled;
}

void FilteredListState::RenderFilterRow(ModalFrame& frame,
                                        std::string_view placeholder,
                                        std::string_view prefix) const {
  if (filter.Empty()) {
    frame.Row(frame.theme().Fg(ThemeToken::kAccent, prefix) +
              frame.theme().Fg(ThemeToken::kMuted, placeholder));
  } else {
    frame.InputRow(prefix, filter.value);
  }
}

namespace {

// ---- Completion & Hotkeys Overlays ----------------------------------------

bool HandleOverlayKey(CompletionOverlay& c, const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.up") ||
      kb.MatchesKeyId(ctx.key_id, "tui.select.down")) {
    if (!c.items.empty()) {
      c.index =
          StepIndex(c.index, c.items.size(),
                    kb.MatchesKeyId(ctx.key_id, "tui.select.up") ? -1 : 1);
      ctx.controller.Render();
    }
    return true;
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.page_up") ||
      kb.MatchesKeyId(ctx.key_id, "tui.select.page_down")) {
    if (!c.items.empty()) {
      const std::size_t next =
          PageIndex(c.index, c.items.size(),
                    kb.MatchesKeyId(ctx.key_id, "tui.select.page_up") ? -1 : 1,
                    ctx.engine.AutocompleteMaxVisible());
      if (next != c.index) {
        c.index = next;
        ctx.controller.Render();
      }
    }
    return true;
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.confirm") ||
      kb.MatchesKeyId(ctx.key_id, "tui.input.tab")) {
    const bool confirm = kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
    if (!c.items.empty()) {
      const auto req = c.request;
      const auto item = c.items[c.index];
      ctx.engine.Close();
      ctx.controller.AcceptCompletion(
          req, item,
          confirm && req.kind == CompletionRequest::Kind::kSlashCommand);
    } else if (!confirm) {
      ctx.controller.RefreshCompletion(/*allow_exact=*/true);
      ctx.controller.Render();
    }
    return true;
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    ctx.engine.CloseCompletion();
    ctx.controller.Render();
    return true;
  }
  return false;
}

OverlaySpec RenderOverlay(HotkeysOverlay& h, const OverlayRenderCtx& ctx) {
  ModalFrame frame(ctx.theme, ctx.screen_w, ctx.screen_h, "Hotkeys");
  const int total = static_cast<int>(h.lines.size());
  const int body = frame.avail_body();
  h.scroll = std::clamp(h.scroll, 0, std::max(0, total - body));
  for (int i = h.scroll; i < std::min(total, h.scroll + body); ++i) {
    frame.Row(h.lines[static_cast<std::size_t>(i)]);
  }
  frame.Footer("up/down scroll, Esc close");
  return frame.Finish();
}

bool HandleOverlayKey(HotkeysOverlay& h, const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.cancel"))
    ctx.engine.Close();
  else if (kb.MatchesKeyId(ctx.key_id, "tui.select.up"))
    h.scroll = std::max(0, h.scroll - 1);
  else if (kb.MatchesKeyId(ctx.key_id, "tui.select.down"))
    ++h.scroll;
  else if (kb.MatchesKeyId(ctx.key_id, "tui.select.page_up"))
    h.scroll = std::max(0, h.scroll - 10);
  else if (kb.MatchesKeyId(ctx.key_id, "tui.select.page_down"))
    h.scroll += 10;
  else
    return true;
  ctx.controller.Render();
  return true;
}

// ---- Simple Selector (Fork / Trust) ---------------------------------------

struct TrustMeta {
  std::string trust_path{};
  std::optional<std::string> parent_path{};
  std::optional<pike::config::ProjectTrustEntry> saved{};
  std::string saved_text{"none"};
};

TrustMeta ResolveTrustMeta(const pike::session::ReadModelBase& base) {
  TrustMeta m;
  if (const auto opts = pike::config::GetProjectTrustOptions(base.cwd, false);
      !opts.empty() && opts.front().saved_path.has_value()) {
    m.trust_path = *opts.front().saved_path;
  }
  m.parent_path = pike::config::GetProjectTrustParentPath(base.cwd);
  if (!base.resources.config_dir.empty()) {
    if (auto res =
            pike::config::ProjectTrustStore{base.resources.config_dir}.GetEntry(
                base.cwd);
        !res.has_value()) {
      m.saved_text =
          "unavailable (" + SanitizeUntrustedOneLine(res.error().message) + ")";
    } else if (res->has_value()) {
      m.saved = *res;
      const std::string lbl = m.saved->decision ? "trusted" : "untrusted";
      const std::string safe = SanitizeUntrustedOneLine(m.saved->path);
      m.saved_text = (!m.trust_path.empty() && m.saved->path != m.trust_path)
                         ? (lbl + " (inherited from " + safe + ")")
                         : (lbl + " (" + safe + ")");
    }
  }
  return m;
}

bool IsSavedTrustOption(const SelectorItem& item, const TrustMeta& m) {
  if (!m.saved.has_value()) return false;
  if (item.value == "trust") {
    return m.saved->decision && !m.trust_path.empty() &&
           m.saved->path == m.trust_path;
  }
  if (item.value == "parent") {
    return m.saved->decision && m.parent_path.has_value() &&
           m.saved->path == *m.parent_path;
  }
  return item.value == "untrust" && !m.saved->decision &&
         !m.trust_path.empty() && m.saved->path == m.trust_path;
}

OverlaySpec RenderOverlay(SimpleSelectorOverlay& s,
                          const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  const bool is_trust = s.kind == SimpleSelectorOverlay::Kind::kTrust;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h,
                   is_trust ? "Project trust" : "Fork from message");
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
      s.list.RenderWindowed(
          frame, s.items.size(), std::max(1, frame.avail_body() - (sp ? 7 : 4)),
          [&](std::size_t i, bool sel) {
            return Cursor(sel, t) +
                   CheckMark(IsSavedTrustOption(s.items[i], meta), t) +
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
  } else {
    if (s.items.empty()) {
      frame.Dim("(none)");
    } else {
      s.list.RenderWindowed(
          frame, s.items.size(), frame.avail_body(),
          [&](std::size_t i, bool sel) {
            std::string row = Cursor(sel, t) + Label(sel, s.items[i].label, t);
            if (!s.items[i].detail.empty()) {
              row += "  " + t.Fg(ThemeToken::kMuted, s.items[i].detail);
            }
            return row;
          });
    }
    frame.Footer("up/down, PageUp/PageDown, Enter, Esc");
  }
  return frame.Finish();
}

bool HandleOverlayKey(SimpleSelectorOverlay& s, const OverlayKeyCtx& ctx) {
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    ctx.engine.Close();
    ctx.controller.Render();
    return true;
  }
  if (s.list.HandleNavKey(ctx.key_id, ctx.kb, s.items.size())) {
    ctx.controller.Render();
    return true;
  }
  if (s.kind == SimpleSelectorOverlay::Kind::kTrust && !s.items.empty() &&
      (IsPlainText(ctx.event, "k") || IsPlainText(ctx.event, "j"))) {
    s.list.index =
        StepIndex(s.list.index, s.items.size(), ctx.event.text == "k" ? -1 : 1);
    ctx.controller.Render();
    return true;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    if (s.items.empty()) {
      ctx.engine.Close();
      ctx.controller.Render();
      return true;
    }
    const auto kind = s.kind;
    const std::string val =
        s.items[std::min(s.list.index, s.items.size() - 1)].value;
    ctx.engine.Close();
    if (kind == SimpleSelectorOverlay::Kind::kFork)
      ctx.controller.ForkSession(val);
    else
      ctx.controller.SetProjectTrust(val);
  }
  return true;
}

// ---- Settings Overlay -----------------------------------------------------

constexpr const char* kClearOverrideValue = "__clear__";

struct SubmenuOption {
  std::string value{};
  std::string label{};
  std::string description{};
  bool is_current{false};
};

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

bool IsSearchableSubmenu(SettingsSubmenuKind k) noexcept {
  return k == SettingsSubmenuKind::kThemeSingle ||
         k == SettingsSubmenuKind::kThemeAutoLightPick ||
         k == SettingsSubmenuKind::kThemeAutoDarkPick ||
         k == SettingsSubmenuKind::kModelThinkingModel;
}

std::vector<SubmenuOption> ActiveSubmenuOptions(const SettingsOverlay& s) {
  auto filter_opts = [&](std::vector<SubmenuOption> raw) {
    if (s.sub.filter.Empty()) return raw;
    const auto idx = FuzzyFilterIndices(
        raw.size(), s.sub.filter.value,
        [&](std::size_t i) { return raw[i].label + " " + raw[i].description; });
    std::vector<SubmenuOption> out;
    out.reserve(idx.size());
    for (const std::size_t i : idx) out.push_back(std::move(raw[i]));
    return out;
  };
  auto build_themes = [&](bool include_auto) {
    const std::string& active =
        s.submenu == SettingsSubmenuKind::kThemeAutoLightPick
            ? s.light_theme
            : (s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick
                   ? s.dark_theme
                   : s.single_theme);
    std::vector<SubmenuOption> out;
    if (std::find(s.available_themes.begin(), s.available_themes.end(),
                  "system") != s.available_themes.end()) {
      out.push_back({"system", "system",
                     "Theme created from your terminal's colors",
                     active == "system"});
    }
    if (include_auto) {
      out.push_back(
          {"/", "automatic",
           "Use separate themes for light and dark terminal appearance",
           false});
    }
    for (const auto& name : s.available_themes) {
      if (name != "system") out.push_back({name, name, "", active == name});
    }
    return filter_opts(std::move(out));
  };

  switch (s.submenu) {
    case SettingsSubmenuKind::kThemeSingle:
      return build_themes(true);
    case SettingsSubmenuKind::kThemeAutoLightPick:
    case SettingsSubmenuKind::kThemeAutoDarkPick:
      return build_themes(false);
    case SettingsSubmenuKind::kThemeAutomatic:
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
    case SettingsSubmenuKind::kModelThinkingModel: {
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
    case SettingsSubmenuKind::kModelThinkingLevel: {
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
    case SettingsSubmenuKind::kNone:
      return {};
  }
  return {};
}

std::vector<std::size_t> FilterSettingsItems(
    const std::vector<SettingsItemSpec>& items, std::string_view query) {
  if (query.empty()) {
    std::vector<std::size_t> out(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) out[i] = i;
    return out;
  }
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

void PreviewSettingsTheme(const SettingsOverlay& s,
                          const std::vector<SubmenuOption>& opts,
                          TuiController& controller) {
  if ((s.submenu != SettingsSubmenuKind::kThemeSingle &&
       s.submenu != SettingsSubmenuKind::kThemeAutoLightPick &&
       s.submenu != SettingsSubmenuKind::kThemeAutoDarkPick) ||
      opts.empty() || s.sub.index >= opts.size()) {
    return;
  }
  const std::string& val = opts[s.sub.index].value;
  controller.PreviewTheme(val == "/" ? (s.light_theme + "/" + s.dark_theme)
                                     : val);
}

void RenderSettingsMain(SettingsOverlay& s, ModalFrame& frame, const Theme& t,
                        std::string_view confirm, std::string_view cancel) {
  s.main.RenderFilterRow(frame, "type to filter settings...");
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
    s.main.RenderWindowed(
        frame, vis.size(), std::max(1, frame.avail_body() - 1 - sp - desc_rows),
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
  frame.Footer("Type to filter · " + std::string{confirm} + " change · " +
               std::string{cancel} + " close");
}

OverlaySpec RenderOverlay(SettingsOverlay& s, const OverlayRenderCtx& ctx) {
  struct SubMeta {
    std::string_view title;
    std::string_view prompt;
  };
  constexpr std::array<SubMeta, 7> kMeta = {{
      {"Settings", ""},
      {"Settings › Theme",
       "Select a theme, or choose automatic to follow terminal appearance."},
      {"Settings › Automatic Theme",
       "Choose themes for terminal light and dark appearance."},
      {"Settings › Light Theme",
       "Select the theme to use for light terminal appearance."},
      {"Settings › Dark Theme",
       "Select the theme to use for dark terminal appearance."},
      {"Settings › Per-Model Thinking Level", "Select a model to configure"},
      {"", "Select default thinking level for this model"},
  }};
  const auto& m = kMeta[static_cast<std::size_t>(s.submenu)];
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
  if (IsSearchableSubmenu(s.submenu)) {
    s.sub.RenderFilterRow(frame, "type to filter...");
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
    const bool show_chk = s.submenu != SettingsSubmenuKind::kThemeAutomatic &&
                          s.submenu != SettingsSubmenuKind::kModelThinkingModel;
    s.sub.RenderWindowed(
        frame, opts.size(), std::max(1, frame.avail_body() - used - desc_rows),
        [&](std::size_t i, bool sel) {
          const auto& opt = opts[i];
          std::string row = Cursor(sel, t) +
                            (show_chk ? CheckMark(opt.is_current, t) : "") +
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

void EnterSettingsSubmenu(SettingsOverlay& s, SettingsSubmenuKind kind,
                          std::string_view focus_val, bool preview,
                          TuiController& controller) {
  s.sub.filter.Clear();
  s.submenu = kind;
  const auto opts = ActiveSubmenuOptions(s);
  s.sub.index =
      focus_val.empty() ? 0 : FindIndexIf(opts.size(), [&](std::size_t i) {
                                return opts[i].value == focus_val;
                              }).value_or(0);
  if (preview)
    PreviewSettingsTheme(s, opts, controller);
  else
    controller.Render();
}

void ExitSettingsSubmenu(SettingsOverlay& s) {
  s.sub.filter.Clear();
  s.submenu = SettingsSubmenuKind::kNone;
  s.main.index = s.saved_main_index;
}

void ConfirmSettingsSubmenu(SettingsOverlay& s, const SubmenuOption& chosen,
                            TuiController& controller) {
  switch (s.submenu) {
    case SettingsSubmenuKind::kThemeSingle:
      if (chosen.value == "/") {
        s.sub.filter.Clear();
        s.submenu = SettingsSubmenuKind::kThemeAutomatic;
        s.sub.index = 0;
        controller.PreviewTheme(s.light_theme + "/" + s.dark_theme);
      } else {
        s.single_theme = chosen.value;
        ExitSettingsSubmenu(s);
        controller.ApplyTheme(chosen.value);
      }
      return;
    case SettingsSubmenuKind::kThemeAutomatic:
      if (chosen.value == "light" || chosen.value == "dark") {
        const bool dark = chosen.value == "dark";
        EnterSettingsSubmenu(s,
                             dark ? SettingsSubmenuKind::kThemeAutoDarkPick
                                  : SettingsSubmenuKind::kThemeAutoLightPick,
                             dark ? s.dark_theme : s.light_theme, true,
                             controller);
      } else if (chosen.value == "apply") {
        ExitSettingsSubmenu(s);
        controller.ApplyTheme(s.light_theme + "/" + s.dark_theme);
      } else if (chosen.value == "single") {
        s.single_theme = s.terminal_appearance == ThemeAppearance::kLight
                             ? s.light_theme
                             : s.dark_theme;
        EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeSingle,
                             s.single_theme, true, controller);
      }
      return;
    case SettingsSubmenuKind::kThemeAutoLightPick:
    case SettingsSubmenuKind::kThemeAutoDarkPick: {
      const bool dark = s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick;
      (dark ? s.dark_theme : s.light_theme) = chosen.value;
      s.sub.filter.Clear();
      s.submenu = SettingsSubmenuKind::kThemeAutomatic;
      s.sub.index = dark ? 1 : 0;
      controller.PreviewTheme(s.light_theme + "/" + s.dark_theme);
      return;
    }
    case SettingsSubmenuKind::kModelThinkingModel: {
      if (chosen.value == "__none__") return;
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
      EnterSettingsSubmenu(
          s, SettingsSubmenuKind::kModelThinkingLevel,
          ov != s.model_thinking_levels.end() ? ov->second : "", false,
          controller);
      return;
    }
    case SettingsSubmenuKind::kModelThinkingLevel: {
      const std::string prov = s.selected_model_provider;
      const std::string mid = s.selected_model_id;
      const std::string key = MakeFullModelId(prov, mid);
      std::optional<pike::ai::ThinkingLevel> parsed;
      if (chosen.value == kClearOverrideValue) {
        s.model_thinking_levels.erase(key);
      } else {
        parsed = pike::ai::ParseThinkingLevel(chosen.value);
        if (parsed.has_value()) s.model_thinking_levels[key] = chosen.value;
      }
      ExitSettingsSubmenu(s);
      controller.SetModelThinkingLevel(prov, mid, parsed);
      return;
    }
    case SettingsSubmenuKind::kNone:
      return;
  }
}

void HandleSettingsSubmenuKey(SettingsOverlay& s, const OverlayKeyCtx& ctx) {
  const auto opts = ActiveSubmenuOptions(s);
  const bool searchable = IsSearchableSubmenu(s.submenu);
  if (ctx.event.IsCtrl('c') && !s.sub.filter.Empty() && searchable) {
    s.sub.filter.Clear();
    s.sub.index = 0;
    PreviewSettingsTheme(s, ActiveSubmenuOptions(s), ctx.controller);
    ctx.controller.Render();
    return;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    if (s.submenu == SettingsSubmenuKind::kThemeAutoLightPick ||
        s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick) {
      const bool dark = s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick;
      s.sub.filter.Clear();
      s.submenu = SettingsSubmenuKind::kThemeAutomatic;
      s.sub.index = dark ? 1 : 0;
      ctx.controller.PreviewTheme(s.light_theme + "/" + s.dark_theme);
    } else if (s.submenu == SettingsSubmenuKind::kThemeSingle ||
               s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
      ExitSettingsSubmenu(s);
      ctx.controller.PreviewTheme(s.original_theme);
    } else if (s.submenu == SettingsSubmenuKind::kModelThinkingLevel) {
      EnterSettingsSubmenu(
          s, SettingsSubmenuKind::kModelThinkingModel,
          MakeFullModelId(s.selected_model_provider, s.selected_model_id),
          false, ctx.controller);
    } else {
      ExitSettingsSubmenu(s);
      ctx.controller.Render();
    }
    return;
  }
  if (s.sub.HandleNavKey(ctx.key_id, ctx.kb, opts.size())) {
    PreviewSettingsTheme(s, opts, ctx.controller);
    ctx.controller.Render();
    return;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    if (!opts.empty()) {
      ConfirmSettingsSubmenu(s, opts[std::min(s.sub.index, opts.size() - 1)],
                             ctx.controller);
    }
    return;
  }
  if (searchable && s.sub.filter.HandleKey(ctx.event, ctx.key_id, ctx.kb)) {
    s.sub.index = 0;
    PreviewSettingsTheme(s, ActiveSubmenuOptions(s), ctx.controller);
    ctx.controller.Render();
  }
}

bool HandleOverlayKey(SettingsOverlay& s, const OverlayKeyCtx& ctx) {
  if (s.submenu != SettingsSubmenuKind::kNone) {
    HandleSettingsSubmenuKey(s, ctx);
    return true;
  }
  const auto vis = FilterSettingsItems(s.items, s.main.filter.value);
  const bool space = IsPlainText(ctx.event, " ") && s.main.filter.Empty();
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm") || space) {
    if (vis.empty()) return true;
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
      const std::string active =
          s.terminal_appearance == ThemeAppearance::kLight ? s.light_theme
                                                           : s.dark_theme;
      s.single_theme = PreferredTheme(s.available_themes,
                                      fixed.empty() ? active : fixed, "system");
      if (pair.has_value()) {
        EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeAutomatic, "", false,
                             ctx.controller);
      } else {
        EnterSettingsSubmenu(s, SettingsSubmenuKind::kThemeSingle,
                             s.single_theme, true, ctx.controller);
        ctx.controller.Render();
      }
    } else if (item.key == "model_thinking_levels") {
      s.saved_main_index = s.main.index;
      const std::string focus =
          s.current_model_id.empty()
              ? MakeFullModelId(s.default_provider, s.default_model_id)
              : MakeFullModelId(s.current_provider, s.current_model_id);
      EnterSettingsSubmenu(s, SettingsSubmenuKind::kModelThinkingModel, focus,
                           false, ctx.controller);
    } else {
      ctx.controller.CycleSettingItem(item.key);
    }
    return true;
  }
  DispatchListKeys(
      s.main, ctx, vis.size(), [&]() { s.main.index = 0; },
      /*esc_clears_filter=*/true);
  return true;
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
  std::string out = leading_id ? (m.id + " ") : std::string{};
  out += m.provider + " " + MakeFullModelId(m.provider, m.id) + " " + m.id;
  if (!m.name.empty()) out += " " + m.name;
  if (is_default) out += " default";
  return out;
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
  m.visible_indices.reserve(matches.size());
  for (std::size_t i = 0; i < active.size(); ++i) {
    if (ModelsMatch(active[i], m.default_provider, m.default_model_id)) {
      m.visible_indices.push_back(i);
    }
  }
  for (const std::size_t i : matches) {
    if (!ModelsMatch(active[i], m.default_provider, m.default_model_id)) {
      m.visible_indices.push_back(i);
    }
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
  if (!p.has_value()) return "—";
  if (p->IsFree()) return "free";
  std::array<char, 64> buf{};
  std::snprintf(buf.data(), buf.size(), "$%.2f/$%.2f per 1M",
                p->input_per_million, p->output_per_million);
  return buf.data();
}

OverlaySpec RenderOverlay(ModelOverlay& m, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, "Select model");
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
    frame.Muted("Only showing configured models");
  }
  m.list.RenderFilterRow(frame, "type to filter models...");
  const auto& active = ActiveModelList(m);
  const bool has_st = !m.error_message.empty() || !m.refresh_status.empty();
  const int st_rows = (has_st && frame.avail_body() - 2 >= 5) ? 1 : 0;
  if (m.visible_indices.empty()) {
    frame.Muted(active.empty() && m.list.filter.Empty()
                    ? "  No ready models — run /provider to connect a provider"
                    : "  No matching models");
  } else {
    m.list.Clamp(m.visible_indices.size());
    const int det_rows = (frame.avail_body() - 2 - st_rows >= 4) ? 1 : 0;
    m.list.RenderWindowed(
        frame, m.visible_indices.size(),
        std::max(1, frame.avail_body() - 2 - det_rows - st_rows),
        [&](std::size_t i, bool sel) {
          const auto& item = active[m.visible_indices[i]];
          std::string meta;
          if (const auto d = DistinctModelName(item)) {
            meta += " (" + SanitizeUntrustedOneLine(*d) + ")";
          }
          if (!item.provider.empty()) meta += " [" + item.provider + "]";
          if (item.context_window > 0) {
            meta += " " + FormatCompactCount(item.context_window);
          }
          if (item.SupportsReasoning()) meta += " [thinking]";
          if (ModelsMatch(item, m.default_provider, m.default_model_id)) {
            meta += " · default";
          }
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
          " · Pricing: " + FormatPricing(sel_m.pricing));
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
  frame.Footer(KeyLabel(ctx.kb, "tui.select.confirm", "enter") + " select · " +
               KeyLabel(ctx.kb, "app.models.save", "ctrl+s") +
               " set default · " +
               KeyLabel(ctx.kb, "tui.select.cancel", "esc") + " cancel");
  return frame.Finish();
}

bool HandleOverlayKey(ModelOverlay& m, const OverlayKeyCtx& ctx) {
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.input.tab")) {
    if (!m.scoped_models.empty()) {
      m.scope_scoped = !m.scope_scoped;
      RebuildModelVisible(m);
      const auto& active = ActiveModelList(m);
      m.list.index =
          FindIndexIf(m.visible_indices.size(), [&](std::size_t i) {
            return ModelsMatch(active[m.visible_indices[i]], m.current_provider,
                               m.current_model_id);
          }).value_or(0);
      ctx.controller.Render();
    }
    return true;
  }
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  const bool save = ctx.kb.MatchesKeyId(ctx.key_id, "app.models.save");
  if ((confirm || save) && m.list.index < m.visible_indices.size()) {
    const auto chosen = ActiveModelList(m)[m.visible_indices[m.list.index]];
    ctx.engine.Close();
    if (confirm)
      ctx.controller.SelectModel(chosen.id);
    else
      ctx.controller.SelectDefaultModel(chosen.provider, chosen.id);
    return true;
  }
  DispatchListKeys(m.list, ctx, m.visible_indices.size(), [&]() {
    RebuildModelVisible(m);
    m.list.index = 0;
  });
  return true;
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
  if (!s.enabled_ids.has_value()) {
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
    const auto matched = FuzzyFilterIndices(
        ordered.size(), s.list.filter.value, [&](std::size_t i) {
          return ordered[i].available
                     ? ModelSearchText(ordered[i].model, true, false)
                     : ordered[i].full_id;
        });
    s.items.clear();
    s.items.reserve(matched.size());
    for (const std::size_t i : matched)
      s.items.push_back(std::move(ordered[i]));
  }
  s.list.Clamp(s.items.size());
}

void MutateScopedIds(ScopedModelsOverlay& s,
                     const std::vector<std::string>& targets, bool enable) {
  auto cur = s.enabled_ids.has_value() ? *s.enabled_ids : s.all_ids;
  if (enable) {
    std::unordered_set<std::string> present(cur.begin(), cur.end());
    for (const auto& id : targets) {
      if (present.insert(id).second) cur.push_back(id);
    }
    s.enabled_ids = NormalizeScopedEnabled(std::move(cur), s.all_ids);
  } else {
    std::unordered_set<std::string> rm(targets.begin(), targets.end());
    std::vector<std::string> out;
    for (const auto& id : cur) {
      if (!rm.contains(id)) out.push_back(id);
    }
    s.enabled_ids = std::move(out);
  }
}

OverlaySpec RenderOverlay(ScopedModelsOverlay& s, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, "Scoped models");
  std::string count_text = "all enabled";
  if (s.enabled_ids.has_value()) {
    std::unordered_set<std::string> avail(s.all_ids.begin(), s.all_ids.end());
    std::size_t unavail = 0;
    for (const auto& id : *s.enabled_ids) {
      if (!avail.contains(id)) ++unavail;
    }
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

  const int f_rows =
      static_cast<int>(WrapAnsiText(footer, frame.inner_w()).size());
  const int avail = std::max(1, frame.avail_body() - (f_rows - 1));
  frame.Muted("Enable/disable models for Ctrl+P cycling");
  s.list.RenderFilterRow(frame, "type to filter models...");
  const int st_rows = (!s.refresh_status.empty() && avail - 2 >= 5) ? 1 : 0;

  if (s.items.empty()) {
    frame.Muted(s.all_models.empty() && s.list.filter.Empty()
                    ? "  No ready models — run /provider to connect a provider"
                    : "  No matching models");
  } else {
    s.list.Clamp(s.items.size());
    const int det_rows = (avail - 2 - st_rows >= 4) ? 1 : 0;
    s.list.RenderWindowed(
        frame, s.items.size(), std::max(1, avail - 2 - det_rows - st_rows),
        [&](std::size_t i, bool sel) {
          const auto& item = s.items[i];
          const auto& base_id = item.available ? item.model.id : item.full_id;
          const std::string id_str =
              (sel || item.available)
                  ? Label(sel, base_id, t)
                  : t.Strikethrough(t.Fg(ThemeToken::kMuted, base_id));
          std::string meta = item.available ? "" : " [unavailable]";
          if (item.available) {
            if (const auto d = DistinctModelName(item.model)) {
              meta += " (" + SanitizeUntrustedOneLine(*d) + ")";
            }
            meta += " [" + item.model.provider + "]";
          }
          return Cursor(sel, t) + CheckMark(item.available && item.enabled, t) +
                 id_str + t.Fg(ThemeToken::kMuted, meta);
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

bool HandleOverlayKey(ScopedModelsOverlay& s, const OverlayKeyCtx& ctx) {
  auto apply = [&]() {
    s.is_dirty = true;
    RebuildScopedItems(s);
    ctx.controller.ApplyScopedModels(s.enabled_ids, /*persist=*/false);
  };
  if (ctx.kb.MatchesKeyId(ctx.key_id, "app.models.reorder_up") ||
      ctx.kb.MatchesKeyId(ctx.key_id, "app.models.reorder_down")) {
    const int delta =
        ctx.kb.MatchesKeyId(ctx.key_id, "app.models.reorder_up") ? -1 : 1;
    if (!s.enabled_ids.has_value() || s.list.index >= s.items.size())
      return true;
    const std::string target = s.items[s.list.index].full_id;
    auto& list = *s.enabled_ids;
    const auto it = std::find(list.begin(), list.end(), target);
    if (it == list.end()) return true;
    const auto idx = static_cast<std::size_t>(it - list.begin());
    if ((delta < 0 && idx == 0) || (delta > 0 && idx + 1 >= list.size()))
      return true;
    std::swap(list[idx], list[delta < 0 ? idx - 1 : idx + 1]);
    s.is_dirty = true;
    RebuildScopedItems(s);
    if (const auto pos = FindIndexIf(s.items.size(), [&](std::size_t i) {
          return s.items[i].full_id == target;
        })) {
      s.list.index = *pos;
    }
    ctx.controller.ApplyScopedModels(s.enabled_ids, /*persist=*/false);
    return true;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm") ||
      (IsPlainText(ctx.event, " ") && s.list.filter.Empty())) {
    if (s.list.index >= s.items.size()) return true;
    const auto& row = s.items[s.list.index];
    MutateScopedIds(s, {row.full_id}, !row.enabled);
    apply();
    return true;
  }
  const bool enable_all =
      ctx.kb.MatchesKeyId(ctx.key_id, "app.models.enable_all");
  const bool clear_all =
      ctx.kb.MatchesKeyId(ctx.key_id, "app.models.clear_all");
  if (enable_all || clear_all) {
    if (s.list.filter.Empty()) {
      s.enabled_ids = enable_all ? std::nullopt
                                 : std::optional<std::vector<std::string>>{{}};
    } else {
      std::vector<std::string> vis_ids;
      for (const auto& r : s.items) vis_ids.push_back(r.full_id);
      MutateScopedIds(s, vis_ids, enable_all);
    }
    apply();
    return true;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "app.models.toggle_provider")) {
    if (s.list.index >= s.items.size() || !s.items[s.list.index].available) {
      return true;
    }
    const std::string prov = s.items[s.list.index].model.provider;
    std::vector<std::string> pids;
    for (const auto& m : s.all_models) {
      if (m.provider == prov) pids.push_back(MakeFullModelId(m.provider, m.id));
    }
    const auto& cur = s.enabled_ids.has_value() ? *s.enabled_ids : s.all_ids;
    std::unordered_set<std::string> set(cur.begin(), cur.end());
    const bool all_on =
        std::all_of(pids.begin(), pids.end(),
                    [&](const auto& id) { return set.contains(id); });
    MutateScopedIds(s, pids, !all_on);
    apply();
    return true;
  }
  if (ctx.kb.MatchesKeyId(ctx.key_id, "app.models.save")) {
    s.is_dirty = false;
    ctx.controller.ApplyScopedModels(s.enabled_ids, /*persist=*/true);
    return true;
  }
  DispatchListKeys(s.list, ctx, s.items.size(), [&]() {
    if (!s.list.filter.Empty()) s.list.index = 0;
    RebuildScopedItems(s);
  });
  return true;
}

OverlaySpec RenderOverlay(ThinkingOverlay& th, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h,
                   "Thinking Level (current: " + ctx.base.thinking_level + ")");
  frame.Muted(KeyLabel(ctx.kb, "app.thinking.cycle", "shift+tab") +
              " cycles thinking levels in-session");
  th.list.RenderFilterRow(frame, "type to filter thinking levels...");
  if (th.visible_indices.empty()) {
    frame.Muted("  No matching thinking levels");
  } else {
    th.list.RenderWindowed(
        frame, th.visible_indices.size(), std::max(1, frame.avail_body() - 2),
        [&](std::size_t i, bool sel) {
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

bool HandleOverlayKey(ThinkingOverlay& th, const OverlayKeyCtx& ctx) {
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  const bool save = ctx.kb.MatchesKeyId(ctx.key_id, "app.thinking.save");
  if ((confirm || save) && th.list.index < th.visible_indices.size()) {
    const auto chosen = th.levels[th.visible_indices[th.list.index]];
    ctx.engine.Close();
    if (confirm)
      ctx.controller.SetThinkingLevel(chosen);
    else
      ctx.controller.SaveDefaultThinking(chosen);
    return true;
  }
  const auto prev =
      th.list.index < th.visible_indices.size()
          ? std::optional<
                pike::ai::ThinkingLevel>{th.levels[th.visible_indices
                                                       [th.list.index]]}
          : std::nullopt;
  DispatchListKeys(th.list, ctx, th.visible_indices.size(), [&]() {
    th.visible_indices.clear();
    for (std::size_t i = 0; i < th.levels.size(); ++i) {
      const std::string hay =
          std::string{pike::ai::ThinkingLevelName(th.levels[i])} + " " +
          std::string{ThinkingDesc(th.levels[i])};
      if (th.list.filter.Empty() ||
          FuzzyMatch(th.list.filter.value, hay).matches) {
        th.visible_indices.push_back(i);
      }
    }
    th.list.index =
        (!th.list.filter.Empty() && prev.has_value())
            ? FindIndexIf(th.visible_indices.size(),
                          [&](std::size_t i) {
                            return th.levels[th.visible_indices[i]] == *prev;
                          })
                  .value_or(0)
            : 0;
  });
  return true;
}

void RebuildMcpVisible(McpOverlay& mcp) {
  std::string selected;
  if (mcp.list.index < mcp.visible_indices.size() &&
      mcp.visible_indices[mcp.list.index] < mcp.servers.size()) {
    selected = mcp.servers[mcp.visible_indices[mcp.list.index]].name;
  }
  mcp.visible_indices.clear();
  for (std::size_t i = 0; i < mcp.servers.size(); ++i) {
    const auto& s = mcp.servers[i];
    if (mcp.list.filter.Empty() ||
        FuzzyMatch(
            mcp.list.filter.value,
            s.name + " " +
                std::string{pike::tools::McpServerStateToString(s.state)} +
                " " +
                std::string{pike::tools::ToolExposureToString(s.exposure)})
            .matches) {
      mcp.visible_indices.push_back(i);
    }
  }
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
    mcp.list.RenderFilterRow(frame, "type to filter MCP servers...");
    ++used;
  }
  if (mcp.visible_indices.empty()) {
    frame.Muted("  (no matching MCP servers)");
  } else {
    mcp.list.RenderWindowed(
        frame, mcp.visible_indices.size(),
        std::max(1, frame.avail_body() - used), [&](std::size_t i, bool sel) {
          const auto& srv = mcp.servers[mcp.visible_indices[i]];
          const std::string state_name{
              pike::tools::McpServerStateToString(srv.state)};
          const std::string exposure_name{
              pike::tools::ToolExposureToString(srv.exposure)};
          const ThemeToken tok =
              srv.state == pike::tools::McpServerState::kConnected
                  ? ThemeToken::kSuccess
              : srv.state == pike::tools::McpServerState::kNeedsAuth
                  ? ThemeToken::kWarning
              : srv.state == pike::tools::McpServerState::kFailed
                  ? ThemeToken::kError
                  : ThemeToken::kMuted;
          const std::string err =
              srv.error_message.empty()
                  ? ""
                  : (" " + t.Fg(ThemeToken::kError,
                                SanitizeUntrustedOneLine(srv.error_message)));
          return Cursor(sel, t) + Label(sel, srv.name, t) + " " +
                 t.Fg(tok, "(" + state_name + ")") +
                 t.Fg(ThemeToken::kMuted, "  " + exposure_name + " tools=" +
                                              std::to_string(srv.tool_count)) +
                 err;
        });
  }
  frame.Footer("Enter toggle, r reconnect, e exposure, / search, Esc");
  return frame.Finish();
}

bool HandleOverlayKey(McpOverlay& mcp, const OverlayKeyCtx& ctx) {
  const bool cancel = ctx.event.IsCtrl('c') ||
                      ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  if (cancel) {
    if (!mcp.list.filter.Empty()) {
      mcp.list.filter.Clear();
      if (!mcp.search_active) mcp.search_active = false;
      RebuildMcpVisible(mcp);
    } else if (mcp.search_active) {
      mcp.search_active = false;
    } else {
      ctx.engine.Close();
    }
    ctx.controller.Render();
    return true;
  }
  if (mcp.search_active &&
      mcp.list.filter.HandleKey(ctx.event, ctx.key_id, ctx.kb)) {
    RebuildMcpVisible(mcp);
    mcp.list.index = 0;
    ctx.controller.Render();
    return true;
  }
  if (mcp.list.HandleNavKey(ctx.key_id, ctx.kb, mcp.visible_indices.size())) {
    ctx.controller.Render();
    return true;
  }
  if (!mcp.search_active && IsPlainText(ctx.event, "/")) {
    mcp.search_active = true;
    ctx.controller.Render();
    return true;
  }
  if (mcp.list.index >= mcp.visible_indices.size()) return true;
  const auto& sel = mcp.servers[mcp.visible_indices[mcp.list.index]];
  if (ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    ctx.controller.HandleMcpSubcommand((sel.enabled ? "disable " : "enable ") +
                                       sel.name);
  } else if (!mcp.search_active && IsPlainText(ctx.event, "r")) {
    ctx.controller.HandleMcpSubcommand("reconnect " + sel.name);
  } else if (!mcp.search_active && IsPlainText(ctx.event, "e")) {
    const std::string_view next =
        sel.exposure == pike::tools::ToolExposure::kDeferred ? "direct"
        : sel.exposure == pike::tools::ToolExposure::kDirect ? "hidden"
                                                             : "deferred";
    ctx.controller.HandleMcpSubcommand("exposure " + sel.name + " " +
                                       std::string{next});
  }
  return true;
}

// ---- Provider Overlay -----------------------------------------------------

struct ProtocolChoice {
  pike::ai::ProviderProtocol protocol;
  std::string_view name;
  std::string_view desc;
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
  std::string_view label;
  std::string_view desc;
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

std::vector<ProviderOverlayAction> BuildProviderActions(
    const ProviderOverlayEntry& e) {
  std::vector<ProviderOverlayAction> acts = {
      {ProviderActionKind::kSetApiKey,
       e.has_stored_key ? "Update stored API key" : "Enter API key (masked)",
       "Saved to 0600 Provider Credential Store"},
      {ProviderActionKind::kTestConnection, "Test /models connection",
       "Live probe & refresh Model Catalog"},
  };
  if (e.has_stored_key ||
      e.status.auth_source == pike::ai::ProviderAuthSource::kStored) {
    acts.push_back({ProviderActionKind::kLogoutKey,
                    "Remove stored API key (logout)",
                    "Delete saved key from 0600 credential store"});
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

std::string FormatProviderListRow(const ProviderOverlayEntry& e, bool sel,
                                  const Theme& t) {
  if (e.is_add_custom) {
    const std::string lbl = "+ Add custom gateway";
    return Cursor(sel, t) + (sel ? t.Bold(t.Fg(ThemeToken::kAccent, lbl))
                                 : t.Fg(ThemeToken::kAccent, lbl));
  }
  const std::string name = SanitizeUntrustedOneLine(e.status.name);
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
                    "ready · " + std::to_string(e.status.model_count) +
                        (e.status.model_count == 1 ? " model" : " models")));
    return Cursor(sel, t) + Label(sel, name, t) + st +
           t.Fg(ThemeToken::kMuted,
                "  [" +
                    std::string{pike::ai::ProviderAuthSourceName(
                        e.status.auth_source)} +
                    "]");
  }
  return Cursor(sel, t) +
         t.Fg(sel ? ThemeToken::kAccent : ThemeToken::kDim,
              name + (e.status.is_preset ? " [preset]" : "")) +
         "  " +
         t.Fg(ThemeToken::kDim,
              e.status.missing_reason.empty()
                  ? "not configured"
                  : SanitizeUntrustedOneLine(e.status.missing_reason));
}

void RenderProviderActionsHeader(const ProviderOverlayEntry& e,
                                 ModalFrame& frame, const Theme& t) {
  const std::string proto =
      e.status.protocol
          ? std::string{pike::ai::ProviderProtocolName(*e.status.protocol)}
          : e.status.protocol_name;
  const std::string url = SanitizeUntrustedOneLine(e.status.base_url);
  frame.Muted("  Protocol: " + proto + "  URL: " + (url.empty() ? "—" : url));
  const std::string st =
      e.status.ready
          ? (e.unreachable
                 ? "Status: unreachable"
                 : ("Status: ready · " + std::to_string(e.status.model_count) +
                    " model(s) [" +
                    std::string{pike::ai::ProviderAuthSourceName(
                        e.status.auth_source)} +
                    "]"))
          : ("Status: inactive — " +
             SanitizeUntrustedOneLine(e.status.missing_reason));
  frame.Row(
      t.Fg(e.unreachable ? ThemeToken::kError : ThemeToken::kDim, "  " + st));
}

std::string ProviderTitle(const ProviderOverlay& p) {
  switch (p.mode) {
    case ProviderOverlayMode::kList:
      return "Providers";
    case ProviderOverlayMode::kActions:
      return "Provider: " + SanitizeUntrustedOneLine(p.target_provider);
    case ProviderOverlayMode::kApiKeyInput:
      return "API Key: " + SanitizeUntrustedOneLine(p.target_provider);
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
  return "Providers";
}

OverlaySpec RenderOverlay(ProviderOverlay& p, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  const std::string target = SanitizeUntrustedOneLine(p.target_provider);
  const std::string draft_name = SanitizeUntrustedOneLine(p.draft.name);
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, ProviderTitle(p));
  auto banner = [&]() { frame.StatusBanner(p.status_banner, p.status_color); };
  auto choice = [&](bool sel, std::string_view lbl, std::string_view det,
                    bool dim = false) {
    frame.ItemRow(sel, Cursor(sel, t) + Label(sel, lbl, t, dim) + "  " +
                           t.Fg(ThemeToken::kMuted, det));
  };
  auto text_step = [&](std::string_view prompt, std::string_view field,
                       const TextInputState& in) {
    frame.Muted(prompt);
    frame.InputRow(field, in.DisplayValue());
    banner();
  };

  switch (p.mode) {
    case ProviderOverlayMode::kList: {
      frame.Muted("Manage ready providers, presets, and custom gateways");
      const int rows = std::max(
          1, frame.avail_body() - 1 - (p.status_banner.empty() ? 0 : 1));
      if (p.entries.empty()) {
        frame.Muted("  (no providers)");
      } else {
        FilteredListState view{.index = p.list_index};
        view.RenderWindowed(
            frame, p.entries.size(), rows, [&](std::size_t i, bool sel) {
              return FormatProviderListRow(p.entries[i], sel, t);
            });
        p.list_index = view.index;
      }
      banner();
      break;
    }
    case ProviderOverlayMode::kActions:
      if (const auto* e = FindProviderEntry(p.entries, p.target_provider)) {
        RenderProviderActionsHeader(*e, frame, t);
      }
      frame.Blank();
      if (!p.actions.empty())
        p.sub_index = std::min(p.sub_index, p.actions.size() - 1);
      for (std::size_t i = 0; i < p.actions.size(); ++i) {
        choice(i == p.sub_index, p.actions[i].label, p.actions[i].detail);
      }
      banner();
      break;
    case ProviderOverlayMode::kApiKeyInput:
      text_step("  Enter API key for " + target +
                    " (saved to mode-0600 credential store):",
                "  API key: ", p.secret);
      break;
    case ProviderOverlayMode::kAddName:
      text_step(
          "  Choose a short provider name (letters, digits, '-', '_', '.'):",
          "  Name: ", p.input);
      break;
    case ProviderOverlayMode::kAddUrl:
      text_step("  Base URL for '" + draft_name +
                    "' (e.g. https://gateway.example.com/v1 or "
                    "http://127.0.0.1:4000/v1):",
                "  Base URL: ", p.input);
      break;
    case ProviderOverlayMode::kAddProtocol:
      frame.Muted("  Select wire protocol for '" + draft_name + "':");
      p.sub_index = std::min(p.sub_index, kProtocolChoices.size() - 1);
      for (std::size_t i = 0; i < kProtocolChoices.size(); ++i) {
        choice(i == p.sub_index, kProtocolChoices[i].name,
               kProtocolChoices[i].desc);
      }
      banner();
      break;
    case ProviderOverlayMode::kAddAuthMode:
      frame.Muted("  Select authentication mode for '" + draft_name + "':");
      p.sub_index = std::min(p.sub_index, kAuthModeChoices.size() - 1);
      for (std::size_t i = 0; i < kAuthModeChoices.size(); ++i) {
        choice(
            i == p.sub_index, kAuthModeChoices[i].label,
            kAuthModeChoices[i].desc,
            kAuthModeChoices[i].mode == pike::ai::ProviderAuthMode::kNoAuth &&
                !p.draft.is_loopback);
      }
      banner();
      break;
    case ProviderOverlayMode::kAddAuthValue:
      if (p.draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey) {
        text_step("  Enter API key for '" + draft_name +
                      "' (saved to mode-0600 credential store):",
                  "  API key: ", p.secret);
      } else {
        text_step("  Enter environment variable name (e.g. MY_GATEWAY_KEY):",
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
      banner();
      break;
    case ProviderOverlayMode::kProbing:
      frame.Row(t.Fg(ThemeToken::kAccent,
                     "  " + SanitizeUntrustedOneLine(p.probing_message.empty()
                                                         ? "Probing /models..."
                                                         : p.probing_message)));
      break;
  }

  const std::string c = KeyLabel(ctx.kb, "tui.select.confirm", "enter");
  const std::string x = KeyLabel(ctx.kb, "tui.select.cancel", "esc");
  switch (p.mode) {
    case ProviderOverlayMode::kList:
      frame.Footer(c + " select · t test · r reload · " + x + " close");
      break;
    case ProviderOverlayMode::kActions:
      frame.Footer(c + " run · " + x + " back");
      break;
    case ProviderOverlayMode::kApiKeyInput:
      frame.Footer(c + " save & probe · " + x + " back");
      break;
    case ProviderOverlayMode::kAddConfirmHttp:
      frame.Footer(c + "/y confirm insecure http:// · " + x + "/n back");
      break;
    case ProviderOverlayMode::kProbing:
      frame.Footer(x + " close");
      break;
    default:
      frame.Footer(c + " next · " + x + " back");
      break;
  }
  return frame.Finish();
}

void HandleProviderAddWizardKey(ProviderOverlay& p, const OverlayKeyCtx& ctx) {
  const bool cancel = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  auto set_err = [&](std::string msg) {
    SetProviderBanner(p, std::move(msg), ThemeToken::kError);
    ctx.controller.Render();
  };
  auto go = [&](ProviderOverlayMode mode) {
    SetProviderBanner(p);
    p.mode = mode;
    ctx.controller.Render();
  };
  auto proto_idx = [](pike::ai::ProviderProtocol pr) {
    return FindIndexIf(kProtocolChoices.size(),
                       [&](std::size_t i) {
                         return kProtocolChoices[i].protocol == pr;
                       })
        .value_or(0);
  };
  auto auth_idx = [](pike::ai::ProviderAuthMode am) {
    return FindIndexIf(
               kAuthModeChoices.size(),
               [&](std::size_t i) { return kAuthModeChoices[i].mode == am; })
        .value_or(0);
  };
  auto handle_text = [&](TextInputState& field, auto on_back, auto on_confirm) {
    if (cancel) {
      on_back();
    } else if (confirm) {
      on_confirm(std::string{pike::TrimAscii(field.value)});
    } else if (field.HandleKey(ctx.event, ctx.key_id, ctx.kb)) {
      SetProviderBanner(p);
      ctx.controller.Render();
    }
  };
  auto handle_choices = [&](std::size_t count, auto on_back, auto on_confirm) {
    FilteredListState tmp{.index = p.sub_index};
    if (cancel) {
      on_back();
    } else if (tmp.HandleNavKey(ctx.key_id, ctx.kb, count)) {
      p.sub_index = tmp.index;
      SetProviderBanner(p);
      ctx.controller.Render();
    } else if (confirm && p.sub_index < count) {
      on_confirm(p.sub_index);
    }
  };

  switch (p.mode) {
    case ProviderOverlayMode::kAddName:
      handle_text(
          p.input,
          [&]() {
            p.input.Clear();
            go(ProviderOverlayMode::kList);
          },
          [&](const std::string& name) {
            if (const auto st = pike::ai::ValidateProviderName(name); !st) {
              return set_err(st.error().message);
            }
            p.draft.name = name;
            p.input.value = p.draft.base_url;
            go(ProviderOverlayMode::kAddUrl);
          });
      return;
    case ProviderOverlayMode::kAddUrl:
      handle_text(
          p.input,
          [&]() {
            p.input.value = p.draft.name;
            go(ProviderOverlayMode::kAddName);
          },
          [&](const std::string& raw) {
            if (const auto s = pike::ai::ValidateAndNormalizeUrl(raw, false);
                s) {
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
            p.sub_index = proto_idx(p.draft.protocol);
            go(ProviderOverlayMode::kAddProtocol);
          });
      return;
    case ProviderOverlayMode::kAddProtocol:
      handle_choices(
          kProtocolChoices.size(),
          [&]() {
            p.input.value = p.draft.base_url;
            go(ProviderOverlayMode::kAddUrl);
          },
          [&](std::size_t idx) {
            p.draft.protocol = kProtocolChoices[idx].protocol;
            p.sub_index = auth_idx(p.draft.auth_mode);
            go(ProviderOverlayMode::kAddAuthMode);
          });
      return;
    case ProviderOverlayMode::kAddAuthMode:
      handle_choices(
          kAuthModeChoices.size(),
          [&]() {
            p.sub_index = proto_idx(p.draft.protocol);
            go(ProviderOverlayMode::kAddProtocol);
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
              go(ProviderOverlayMode::kAddAuthValue);
            } else if (chosen == pike::ai::ProviderAuthMode::kEnvVar) {
              p.input.value = p.draft.api_key_env;
              go(ProviderOverlayMode::kAddAuthValue);
            } else {
              p.secret.Wipe();
              WipeSecretString(p.draft.api_key);
              p.draft.api_key_env.clear();
              SetProviderBanner(p);
              const ProviderAddDraft submit = p.draft;
              ctx.controller.ProviderAdd(submit);
            }
          });
      return;
    case ProviderOverlayMode::kAddAuthValue: {
      const bool stored =
          p.draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey;
      handle_text(
          stored ? p.secret : p.input,
          [&]() {
            p.secret.Wipe();
            p.sub_index = auth_idx(p.draft.auth_mode);
            go(ProviderOverlayMode::kAddAuthMode);
          },
          [&](const std::string& val) {
            if (stored) {
              if (val.empty()) return set_err("API key must not be empty");
              p.draft.api_key = val;
              p.draft.api_key_env.clear();
              p.secret.Wipe();
            } else {
              if (const auto st = pike::ai::ValidateEnvVarName(val); !st) {
                return set_err(st.error().message);
              }
              p.draft.api_key_env = val;
              WipeSecretString(p.draft.api_key);
            }
            if (p.draft.needs_http_confirm) {
              return go(ProviderOverlayMode::kAddConfirmHttp);
            }
            SetProviderBanner(p);
            const ProviderAddDraft submit = p.draft;
            WipeSecretString(p.draft.api_key);
            ctx.controller.ProviderAdd(submit);
          });
      return;
    }
    case ProviderOverlayMode::kAddConfirmHttp:
      if (cancel || IsPlainText(ctx.event, "n") ||
          IsPlainText(ctx.event, "N")) {
        WipeSecretString(p.draft.api_key);
        p.input.value = p.draft.base_url;
        go(ProviderOverlayMode::kAddUrl);
      } else if (confirm || IsPlainText(ctx.event, "y") ||
                 IsPlainText(ctx.event, "Y")) {
        p.draft.allow_insecure_http = true;
        const ProviderAddDraft submit = p.draft;
        WipeSecretString(p.draft.api_key);
        SetProviderBanner(p);
        ctx.controller.ProviderAdd(submit);
      }
      return;
    default:
      return;
  }
}

bool HandleOverlayKey(ProviderOverlay& p, const OverlayKeyCtx& ctx) {
  if (ctx.event.IsCtrl('c')) {
    ctx.engine.Close();
    ctx.controller.Render();
    return true;
  }
  const bool cancel = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  const bool confirm = ctx.kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  auto go = [&](ProviderOverlayMode mode) {
    SetProviderBanner(p);
    p.mode = mode;
    ctx.controller.Render();
  };
  auto nav = [&](std::size_t& idx, std::size_t count) {
    FilteredListState tmp{.index = idx};
    if (!tmp.HandleNavKey(ctx.key_id, ctx.kb, count)) return false;
    idx = tmp.index;
    return true;
  };

  switch (p.mode) {
    case ProviderOverlayMode::kProbing:
      if (cancel) {
        ctx.engine.Close();
        ctx.controller.Render();
      }
      return true;
    case ProviderOverlayMode::kList:
      if (cancel) {
        ctx.engine.Close();
        ctx.controller.Render();
      } else if (nav(p.list_index, p.entries.size())) {
        ctx.controller.Render();
      } else if (IsPlainText(ctx.event, "r")) {
        ctx.controller.ProviderReload();
      } else if (IsPlainText(ctx.event, "t") &&
                 p.list_index < p.entries.size() &&
                 !p.entries[p.list_index].is_add_custom) {
        ctx.controller.ProviderTest(p.entries[p.list_index].status.name);
      } else if (confirm && p.list_index < p.entries.size()) {
        const auto& e = p.entries[p.list_index];
        if (e.is_add_custom) {
          p.secret.Wipe();
          WipeSecretString(p.draft.api_key);
          p.draft = {};
          p.input.Clear();
          go(ProviderOverlayMode::kAddName);
        } else {
          p.target_provider = e.status.name;
          p.actions = BuildProviderActions(e);
          p.sub_index = 0;
          go(ProviderOverlayMode::kActions);
        }
      }
      return true;
    case ProviderOverlayMode::kActions:
      if (cancel) {
        go(ProviderOverlayMode::kList);
      } else if (nav(p.sub_index, p.actions.size())) {
        SetProviderBanner(p);
        ctx.controller.Render();
      } else if (confirm && p.sub_index < p.actions.size()) {
        SetProviderBanner(p);
        const std::string target = p.target_provider;
        switch (p.actions[p.sub_index].kind) {
          case ProviderActionKind::kSetApiKey:
            p.secret.Wipe();
            go(ProviderOverlayMode::kApiKeyInput);
            break;
          case ProviderActionKind::kTestConnection:
            ctx.controller.ProviderTest(target);
            break;
          case ProviderActionKind::kLogoutKey:
            ctx.controller.ProviderLogout(target);
            break;
          case ProviderActionKind::kRemoveProvider:
            ctx.controller.ProviderRemove(target);
            break;
        }
      }
      return true;
    case ProviderOverlayMode::kApiKeyInput:
      if (cancel) {
        p.secret.Wipe();
        go(ProviderOverlayMode::kActions);
      } else if (confirm) {
        const std::string key{pike::TrimAscii(p.secret.value)};
        if (key.empty()) {
          SetProviderBanner(p, "API key must not be empty", ThemeToken::kError);
          ctx.controller.Render();
          return true;
        }
        const std::string target = p.target_provider;
        p.secret.Wipe();
        SetProviderBanner(p);
        ctx.controller.ProviderLogin(target, key);
      } else if (p.secret.HandleKey(ctx.event, ctx.key_id, ctx.kb)) {
        SetProviderBanner(p);
        ctx.controller.Render();
      }
      return true;
    default:
      HandleProviderAddWizardKey(p, ctx);
      return true;
  }
}

}  // namespace

// ---- OverlayEngine Openers, Refreshers & Dispatch -------------------------

void OverlayEngine::OpenSimpleSelector(SimpleSelectorOverlay::Kind kind,
                                       std::vector<SelectorItem> items) {
  auto& s = active_.emplace<SimpleSelectorOverlay>();
  s.kind = kind;
  s.items = std::move(items);
}

void OverlayEngine::OpenHotkeys(std::vector<std::string> lines) {
  active_.emplace<HotkeysOverlay>().lines = std::move(lines);
}

void OverlayEngine::OpenCompletion(CompletionRequest request,
                                   std::vector<CompletionItem> items) {
  std::size_t prev = 0;
  bool same = false;
  if (auto* cur = ActiveAs<CompletionOverlay>()) {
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

void OverlayEngine::OpenSettings(SettingsOverlay state) {
  active_.emplace<SettingsOverlay>(std::move(state));
}

void OverlayEngine::RefreshSettings(
    std::vector<SettingsItemSpec> items,
    std::map<std::string, std::string> model_thinking_levels,
    std::string global_default_thinking) {
  if (auto* s = ActiveAs<SettingsOverlay>()) {
    s->items = std::move(items);
    s->model_thinking_levels = std::move(model_thinking_levels);
    s->global_default_thinking = std::move(global_default_thinking);
    s->main.Clamp(FilterSettingsItems(s->items, s->main.filter.value).size());
  }
}

void OverlayEngine::OpenModel(ModelOverlay state) {
  auto& m = active_.emplace<ModelOverlay>(std::move(state));
  PrepareModelOverlay(m, /*auto_scope=*/true,
                      std::pair{m.current_provider, m.current_model_id});
}

void OverlayEngine::RefreshModel(std::vector<pike::ai::ModelInfo> all_models,
                                 std::vector<pike::ai::ModelInfo> scoped_models,
                                 std::string refresh_status,
                                 bool refresh_success,
                                 std::string error_message) {
  auto* m = ActiveAs<ModelOverlay>();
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

void OverlayEngine::OpenScopedModels(ScopedModelsOverlay state) {
  RebuildScopedItems(active_.emplace<ScopedModelsOverlay>(std::move(state)));
}

void OverlayEngine::RefreshScopedModels(
    std::vector<pike::ai::ModelInfo> all_models, std::string refresh_status,
    ThemeToken refresh_color) {
  auto* s = ActiveAs<ScopedModelsOverlay>();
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

void OverlayEngine::OpenThinking(ThinkingOverlay state) {
  auto& t = active_.emplace<ThinkingOverlay>(std::move(state));
  t.visible_indices.resize(t.levels.size());
  for (std::size_t i = 0; i < t.levels.size(); ++i) {
    t.visible_indices[i] = i;
    if (pike::ai::ThinkingLevelName(t.levels[i]) == t.current_level) {
      t.list.index = i;
    }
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
  if (auto* m = ActiveAs<McpOverlay>()) {
    m->servers = std::move(servers);
    RebuildMcpVisible(*m);
  }
}

void OverlayEngine::OpenProvider(std::vector<ProviderOverlayEntry> entries,
                                 std::string initial_login_provider) {
  auto& p = active_.emplace<ProviderOverlay>();
  p.entries = std::move(entries);
  if (!initial_login_provider.empty()) {
    if (const auto pos = FindIndexIf(p.entries.size(), [&](std::size_t i) {
          return !p.entries[i].is_add_custom &&
                 p.entries[i].status.name == initial_login_provider;
        })) {
      p.list_index = *pos;
      p.target_provider = p.entries[*pos].status.name;
      p.actions = BuildProviderActions(p.entries[*pos]);
      p.mode = ProviderOverlayMode::kApiKeyInput;
      return;
    }
    SetProviderBanner(p, "Unknown provider: " + initial_login_provider,
                      ThemeToken::kError);
  }
}

void OverlayEngine::RefreshProvider(std::vector<ProviderOverlayEntry> entries,
                                    std::string status_banner,
                                    ThemeToken status_color,
                                    bool return_to_list) {
  auto* p = ActiveAs<ProviderOverlay>();
  if (p == nullptr) return;
  const bool prev_add = p->list_index < p->entries.size() &&
                        p->entries[p->list_index].is_add_custom;
  const std::string prev_name = p->list_index < p->entries.size()
                                    ? p->entries[p->list_index].status.name
                                    : "";
  p->entries = std::move(entries);
  if (!status_banner.empty()) {
    SetProviderBanner(*p, std::move(status_banner), status_color);
  }
  if (return_to_list) {
    p->secret.Wipe();
    WipeSecretString(p->draft.api_key);
    p->input.Clear();
    p->probing_message.clear();
    p->mode = ProviderOverlayMode::kList;
  } else if (p->mode == ProviderOverlayMode::kActions) {
    if (const auto* e = FindProviderEntry(p->entries, p->target_provider)) {
      p->actions = BuildProviderActions(*e);
      p->sub_index = p->actions.empty()
                         ? 0
                         : std::min(p->sub_index, p->actions.size() - 1);
    } else {
      p->mode = ProviderOverlayMode::kList;
    }
  }
  if (p->entries.empty()) {
    p->list_index = 0;
    return;
  }
  p->list_index = FindIndexIf(p->entries.size(), [&](std::size_t i) {
                    return (prev_add && p->entries[i].is_add_custom) ||
                           (!prev_add && !p->entries[i].is_add_custom &&
                            p->entries[i].status.name == prev_name);
                  }).value_or(std::min(p->list_index, p->entries.size() - 1));
}

void OverlayEngine::SetProviderProbing(std::string message) {
  if (auto* p = ActiveAs<ProviderOverlay>()) {
    p->mode = ProviderOverlayMode::kProbing;
    p->probing_message = std::move(message);
    SetProviderBanner(*p);
  }
}

void OverlayEngine::SetProviderError(
    std::string error_message,
    std::optional<ProviderOverlayMode> fallback_mode) {
  if (auto* p = ActiveAs<ProviderOverlay>()) {
    p->probing_message.clear();
    SetProviderBanner(*p, std::move(error_message), ThemeToken::kError);
    if (fallback_mode) p->mode = *fallback_mode;
  }
}

std::optional<OverlaySpec> OverlayEngine::BuildModalOverlay(
    const pike::session::ReadModelBase& base, const Theme& theme,
    int screen_width, int screen_height,
    const KeybindingsManager* keybindings) {
  if (!IsModalOpen()) return std::nullopt;
  const OverlayRenderCtx ctx{base, theme, screen_width, screen_height,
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
  const auto* c = ActiveAs<CompletionOverlay>();
  if (c == nullptr || c->items.empty()) return;
  dock.push_back(TruncateToWidth(
      theme.Bold(c->request.kind == CompletionRequest::Kind::kSlashCommand
                     ? "commands"
                     : "paths") +
          theme.Dim("  (up/down, Enter, Esc)"),
      width));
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

bool OverlayEngine::HandleKey(const InputEvent& event, std::string_view key_id,
                              const KeybindingsManager& kb,
                              const pike::session::ReadModelBase& base,
                              TuiController& controller) {
  const OverlayKeyCtx ctx{event, key_id, kb, base, *this, controller};
  return std::visit(
      [&](auto& state) -> bool {
        if constexpr (std::is_same_v<std::decay_t<decltype(state)>,
                                     std::monostate>) {
          return false;
        } else {
          return HandleOverlayKey(state, ctx);
        }
      },
      active_);
}

}  // namespace pike::tui::detail
