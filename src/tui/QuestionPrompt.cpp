#include "QuestionPrompt.hpp"

#include "OverlayInternal.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/session/Interaction.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

namespace {

using pike::tools::McpElicitationAction;
using FieldKind = ElicitationField::Kind;

constexpr int kMaxLabelWidth = 36;
constexpr int kMaxVisibleOptions = 12;
constexpr int kMaxOptionWidth = 30;

std::string FieldLabel(const ElicitationField& field) {
  return RevealUntrusted(field.label, false) + (field.required ? " *" : "");
}

std::string FieldValue(const ElicitationField& field) {
  if (field.TakesText()) return RevealUntrusted(field.text, false);
  std::string out;
  for (const auto& option : field.options) {
    if (!option.chosen) continue;
    if (!out.empty()) out += ", ";
    out += RevealUntrusted(option.label, false);
  }
  return out;
}

// Puts text of the server behind a bar, so that no line of it can pass for a
// row of the form.
void AppendQuoted(PromptLines& out, const Theme& theme, std::string_view text,
                  int width, int indent, ThemeToken color) {
  PromptLines lines;
  AppendUntrusted(lines, theme, "", text, width - indent - 2, 0, color);
  const std::string bar =
      std::string(static_cast<std::size_t>(indent), ' ') + theme.Dim("│ ");
  for (const auto& line : lines) out.push_back(bar + line);
}

int LabelWidth(const std::vector<ElicitationField>& fields, int width) {
  int widest = 0;
  for (const auto& field : fields) {
    widest = std::max(widest, VisibleWidth(FieldLabel(field)));
  }
  return std::min({widest, kMaxLabelWidth, width / 2});
}

// How often Space was pressed: quick presses arrive as one event.
int SpacesTyped(const InputEvent& event) {
  const bool only_spaces =
      event.key == Key::kText && !event.ctrl && !event.alt &&
      std::ranges::all_of(event.text, [](char c) { return c == ' '; });
  return only_spaces ? static_cast<int>(event.text.size()) : 0;
}

}  // namespace

bool QuestionPrompt::Follow(const pike::session::ReadModelBase& base) {
  const auto* open =
      OpenInteraction<pike::session::McpElicitationInteraction>(base);
  if (open == nullptr) {
    if (IsOpen()) *this = {};
    return false;
  }
  if (open->interaction_id == id_) return false;
  *this = {};
  id_ = open->interaction_id;
  request_ =
      std::get<pike::session::McpElicitationInteraction>(open->payload).request;
  auto fields = tools::ParseElicitationForm(request_.requested_schema_json);
  if (fields.has_value()) {
    fields_ = std::move(*fields);
    actions_.push_back(Action::kAccept);
  } else {
    cannot_show_ = fields.error().message;
  }
  actions_.push_back(Action::kDecline);
  // Without fields to look at first, Enter must not say yes.
  if (fields_.empty()) selected_ = actions_.size() - 1;
  return true;
}

pike::session::ResolveInteraction QuestionPrompt::Answer(
    McpElicitationAction action,
    std::optional<std::string> content_json) const {
  return {.interaction_id = id_,
          .resolution = pike::session::McpElicitationResolution{
              .response = {.action = action,
                           .content_json = std::move(content_json)}}};
}

void QuestionPrompt::Select(std::size_t row) {
  selected_ = row;
  option_ = 0;
  problem_.clear();
  details_ = {};
}

std::optional<pike::session::ResolveInteraction> QuestionPrompt::Accept() {
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (auto problem = fields_[i].Problem()) {
      Select(i);
      problem_ = std::move(*problem);
      return std::nullopt;
    }
  }
  return Answer(McpElicitationAction::kAccept,
                tools::EncodeElicitationContent(fields_));
}

void QuestionPrompt::EditField(ElicitationField& field, const InputEvent& event,
                               std::string_view key_id,
                               const KeybindingsManager& keys) {
  if (field.TakesText()) {
    TextInputState input{.value = std::move(field.text)};
    if (HandleTextInputKey(input, event, key_id, keys,
                           {.allow_ctrl_u = true,
                            .allow_ctrl_w = true,
                            .allow_paste = true})) {
      problem_.clear();
    }
    field.text = std::move(input.value);
    return;
  }
  const int spaces = SpacesTyped(event);
  const int arrow = event.key == Key::kLeft    ? -1
                    : event.key == Key::kRight ? 1
                                               : 0;
  if (spaces == 0 && arrow == 0) return;
  details_ = {};
  if (field.kind != FieldKind::kSelectMany) {
    field.Cycle(arrow);
    for (int i = 0; i < spaces; ++i) field.Cycle(1);
  } else if (spaces > 0) {
    auto& option = field.options[option_];
    option.chosen = option.chosen != (spaces % 2 == 1);
  } else {
    option_ = StepIndex(option_, field.options.size(), arrow);
    return;
  }
  problem_.clear();
}

std::optional<pike::session::ResolveInteraction> QuestionPrompt::HandleKey(
    const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& keys) {
  if (question_.HandleKey(key_id, keys)) {
    (void)details_.HandleKey(key_id, keys);
    return std::nullopt;
  }
  if (keys.MatchesKeyId(key_id, "tui.select.cancel")) {
    return Answer(McpElicitationAction::kCancel);
  }
  ElicitationField* field = SelectedField();
  const bool confirm = keys.MatchesKeyId(key_id, "tui.select.confirm");
  if (confirm && field == nullptr) {
    return actions_[selected_ - fields_.size()] == Action::kAccept
               ? Accept()
               : Answer(McpElicitationAction::kDecline);
  }
  const std::size_t count = fields_.size() + actions_.size();
  if (keys.MatchesKeyId(key_id, "tui.select.up") ||
      event.key == Key::kShiftTab) {
    Select(StepIndex(selected_, count, -1));
  } else if (confirm || event.key == Key::kTab ||
             keys.MatchesKeyId(key_id, "tui.select.down")) {
    Select(StepIndex(selected_, count, 1));
  } else if (field != nullptr) {
    EditField(*field, event, key_id, keys);
  }
  return std::nullopt;
}

PromptLines QuestionPrompt::RenderFields(const Theme& theme, int width,
                                         int visible, CursorPosition& cursor) {
  PromptLines out;
  const int count = static_cast<int>(fields_.size());
  const int marked = std::min(static_cast<int>(selected_), count - 1);
  const auto [start, end] =
      ComputeWindow(count, static_cast<std::size_t>(marked), visible);
  const int label_width = LabelWidth(fields_, width);
  for (int i = start; i < end; ++i) {
    const auto index = static_cast<std::size_t>(i);
    const ElicitationField& field = fields_[index];
    const bool on = index == selected_;
    const std::string head =
        Cursor(on, theme) +
        Label(on,
              PadToWidth(TruncateToWidth(FieldLabel(field), label_width),
                         label_width),
              theme) +
        "  ";
    const std::string value = FieldValue(field);
    if (on && field.TakesText()) {
      CursorPosition at{};
      std::string line = RenderInputLine(theme, head, value, width, at);
      cursor = {
          .visible = true, .row = static_cast<int>(out.size()), .col = at.col};
      out.push_back(std::move(line));
    } else {
      out.push_back(TruncateToWidth(
          head + (value.empty()
                      ? theme.Dim("not set")
                      : theme.Fg(on ? ThemeToken::kAccent : ThemeToken::kMuted,
                                 value)),
          width));
    }
  }
  if (end - start < count) {
    out.push_back(theme.Dim("  (" + std::to_string(marked + 1) + "/" +
                            std::to_string(count) + ")"));
  }
  return out;
}

std::size_t QuestionPrompt::FocusedOption(const ElicitationField& field) const {
  if (field.kind == FieldKind::kSelectMany) return option_;
  const auto it =
      std::ranges::find_if(field.options, &ElicitationField::Option::chosen);
  return it == field.options.end()
             ? 0
             : static_cast<std::size_t>(it - field.options.begin());
}

std::string QuestionPrompt::OptionsLine(const Theme& theme,
                                        const ElicitationField& field,
                                        int visible) const {
  const bool many = field.kind == FieldKind::kSelectMany;
  const std::size_t focus = FocusedOption(field);
  const int count = static_cast<int>(field.options.size());
  const auto [start, end] = ComputeWindow(count, focus, visible);
  std::string out;
  for (int i = start; i < end; ++i) {
    const auto index = static_cast<std::size_t>(i);
    const auto& option = field.options[index];
    const std::string label =
        TruncateToWidth(RevealUntrusted(option.label, false), kMaxOptionWidth);
    if (i > start) out += "  ";
    if (many) out += option.chosen ? "[x] " : "[ ] ";
    out += Label(many ? index == option_ : option.chosen, label, theme);
  }
  if (end - start < count) {
    out += theme.Dim("  (" + std::to_string(focus + 1) + "/" +
                     std::to_string(count) + ")");
  }
  return out;
}

PromptLines QuestionPrompt::RenderOptions(const Theme& theme, int width,
                                          int most) {
  const ElicitationField* field = SelectedField();
  if (field == nullptr || field->options.empty()) return {};
  PromptLines lines;
  for (int visible = kMaxVisibleOptions; visible > 0; --visible) {
    lines = WrapAnsiText(OptionsLine(theme, *field, visible),
                         std::max(1, width - 2));
    if (static_cast<int>(lines.size()) <= most) break;
  }
  for (auto& line : lines) line.insert(0, "  ");
  return lines;
}

PromptLines QuestionPrompt::DescribeField(const Theme& theme, int width) {
  PromptLines out;
  const ElicitationField* field = SelectedField();
  if (field == nullptr) return out;
  const auto add = [&](std::string_view text, ThemeToken color) {
    if (!text.empty()) AppendQuoted(out, theme, text, width, 2, color);
  };
  const auto add_if_cut = [&](std::string_view what, std::string_view text,
                              int room) {
    if (VisibleWidth(text) > room) {
      add(std::string{what} + std::string{text}, ThemeToken::kMuted);
    }
  };
  if (!field->options.empty()) {
    add_if_cut(
        "option: ",
        RevealUntrusted(field->options[FocusedOption(*field)].label, false),
        kMaxOptionWidth);
  }
  const int label_width = LabelWidth(fields_, width);
  add_if_cut("title: ", FieldLabel(*field), label_width);
  add(field->description, ThemeToken::kMuted);
  add(field->DescribeRules(), ThemeToken::kDim);
  // Two columns each for the arrow and the gap, one for the cursor.
  add_if_cut("value: ", FieldValue(*field), width - label_width - 5);
  return out;
}

std::string QuestionPrompt::Hint(const KeybindingsManager& keys) {
  const std::string enter = KeyLabel(&keys, "tui.select.confirm", "Enter");
  const ElicitationField* field = SelectedField();
  std::string out;
  if (field == nullptr) {
    out = enter + " to select";
  } else {
    if (field->kind == FieldKind::kSelectMany) {
      out = "←/→ to move · Space to choose · ";
    } else if (!field->TakesText()) {
      out = "Space or ←/→ to change · ";
    }
    out += enter + " for the next row";
  }
  return out + " · " + KeyLabel(&keys, "tui.select.cancel", "Esc") +
         " to cancel";
}

std::vector<std::string> QuestionPrompt::Render(const Theme& theme,
                                                const KeybindingsManager& keys,
                                                int width, int rows,
                                                CursorPosition& cursor) {
  PromptLines question;
  AppendQuoted(question, theme, request_.message, width, 0, ThemeToken::kText);
  if (!cannot_show_.empty()) {
    AppendUntrusted(question, theme,
                    "This form cannot be answered here: ", cannot_show_, width,
                    2, ThemeToken::kWarning);
  }
  const auto options = RenderOptions(theme, width, std::max(1, rows / 10));
  const auto details = DescribeField(theme, width);

  // Shares the lines out between the three parts that scroll.
  constexpr int kLeastRows = 13;
  constexpr int kAround = 6;  // The borders and the footer.
  const int question_lines = static_cast<int>(question.size());
  const int detail_lines = static_cast<int>(details.size());
  const int field_count = static_cast<int>(fields_.size());
  const int extra =
      static_cast<int>(options.size()) + (problem_.empty() ? 0 : 1);
  int question_rows = std::min(question_lines, 2);
  int detail_rows = std::min(detail_lines, 2);
  int field_rows = std::min(field_count, 2);
  // The title, two empty lines and the hint are always there.
  int spare = std::min(std::max(kLeastRows, rows / 2 - 2) + extra +
                           std::min(detail_lines, 6),
                       rows - kAround) -
              4 - static_cast<int>(actions_.size()) - extra - question_rows -
              detail_rows - field_rows;
  const auto grow = [&spare](int& part, int wanted) {
    const int more = std::clamp(wanted - part, 0, std::max(0, spare));
    part += more;
    spare -= more;
  };
  grow(field_rows, std::min(field_count, 4));
  grow(question_rows, std::min(question_lines, 3));
  grow(detail_rows, std::min(detail_lines, 6));
  grow(field_rows, field_count);
  grow(question_rows, question_lines);
  grow(detail_rows, detail_lines);
  // One line goes to the counter when not all fields fit.
  const int visible = field_rows < field_count ? field_rows - 1 : field_count;

  PromptLines out;
  out.push_back(theme.Bold(TruncateToWidth(
      RevealUntrusted(request_.server_name, false) + " asks:", width)));
  question_.Append(out, question, question_rows, width, theme, keys);
  out.emplace_back();
  if (field_count > 0) {
    CursorPosition at{};
    auto lines = RenderFields(theme, width, visible, at);
    if (at.visible) {
      cursor = at;
      cursor.row += static_cast<int>(out.size());
    }
    std::ranges::move(lines, std::back_inserter(out));
    std::ranges::copy(options, std::back_inserter(out));
    details_.Append(out, details, detail_rows, width, theme, keys);
    if (!problem_.empty()) {
      out.push_back("  " + theme.Fg(ThemeToken::kError,
                                    TruncateToWidth(problem_, width - 2)));
    }
    out.emplace_back();
  }
  for (std::size_t i = 0; i < actions_.size(); ++i) {
    const bool on = selected_ == fields_.size() + i;
    const std::string_view text = actions_[i] == Action::kDecline ? "Decline"
                                  : fields_.empty()               ? "Accept"
                                                                  : "Submit";
    out.push_back(Cursor(on, theme) + Label(on, text, theme));
  }
  out.push_back(theme.Dim(TruncateToWidth(Hint(keys), width)));
  return out;
}

}  // namespace pike::tui::detail
