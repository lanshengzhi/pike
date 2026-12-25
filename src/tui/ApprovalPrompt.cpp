#include "ApprovalPrompt.hpp"

#include "OverlayInternal.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

namespace {

using pike::tools::ToolApprovalDecisionKind;
using pike::tools::ToolApprovalRequest;

using Lines = PromptLines;

// Indented below their own heading, so that no argument name looks like one of
// the prompt's labels.
void AppendArguments(Lines& out, const Theme& theme,
                     const ToolApprovalRequest& request, int width,
                     std::string_view already_shown = {}) {
  const auto parsed = pike::json::Parse(request.arguments_json);
  const pike::json::Object* args = parsed ? parsed->AsObject() : nullptr;
  if (args == nullptr) {
    if (!request.arguments_json.empty()) {
      AppendUntrusted(out, theme, "arguments: ", request.arguments_json, width);
    }
    return;
  }
  bool heading = false;
  for (const auto& [name, value] : *args) {
    if (name == already_shown) continue;
    if (!std::exchange(heading, true)) {
      out.push_back(theme.Fg(ThemeToken::kMuted, "arguments:"));
    }
    const std::string* text = value.AsString();
    AppendUntrusted(out, theme, "  ",
                    RevealUntrusted(name, /*keep_newlines=*/false) + ": " +
                        (text != nullptr ? *text : pike::json::Write(value)),
                    width, /*indent=*/4);
  }
}

// What the operator needs to decide: the reason, then the whole command, or
// the paths and arguments.
Lines DescribeRequest(const ToolApprovalRequest& request, const Theme& theme,
                      int width) {
  Lines out;
  if (!request.reason.empty()) {
    AppendUntrusted(out, theme, "reason: ", request.reason, width);
  }
  if (!request.command.empty()) {
    AppendUntrusted(out, theme, "$ ", request.command, width);
    AppendArguments(out, theme, request, width, "command");
    return out;
  }
  for (const std::string& path : request.target_paths) {
    if (std::ranges::contains(request.outside_root_paths, path)) {
      AppendUntrusted(out, theme, "outside the workspace: ", path, width, 2,
                      ThemeToken::kWarning);
    } else {
      AppendUntrusted(out, theme, "path: ", path, width);
    }
  }
  // The transcript shows the arguments of a direct call, but not of a call
  // made by a script.
  if (request.target_paths.empty() || request.nested_in_codemode) {
    AppendArguments(out, theme, request, width);
  }
  return out;
}

}  // namespace

bool ApprovalPrompt::Follow(const pike::session::ReadModelBase& base) {
  const auto* open =
      OpenInteraction<pike::session::ToolApprovalInteraction>(base);
  if (open == nullptr) {
    if (IsOpen()) Close();
    return false;
  }
  if (open->interaction_id == id_) return false;
  Close();
  id_ = open->interaction_id;
  request_ =
      std::get<pike::session::ToolApprovalInteraction>(open->payload).request;
  options_.push_back({Choice::kAllow, "Allow"});
  if (!request_.proposed_session_grants.empty()) {
    options_.push_back({Choice::kAllowForSession, {}});
  }
  selected_ = options_.size();
  options_.push_back({Choice::kDecline, "Decline"});
  options_.push_back({Choice::kDeclineWithFeedback, "Decline with feedback…"});
  return true;
}

pike::session::ResolveInteraction ApprovalPrompt::Answer(
    ToolApprovalDecisionKind kind, std::string feedback) const {
  return {.interaction_id = id_,
          .resolution = pike::session::ToolApprovalResolution{
              .decision = {.kind = kind, .feedback = std::move(feedback)}}};
}

std::optional<pike::session::ResolveInteraction> ApprovalPrompt::HandleKey(
    const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& keys) {
  const bool confirm = keys.MatchesKeyId(key_id, "tui.select.confirm");
  const bool cancel = keys.MatchesKeyId(key_id, "tui.select.cancel");
  if (scroll_.HandleKey(key_id, keys)) return std::nullopt;
  if (writing_feedback_) {
    if (confirm) {
      return Answer(ToolApprovalDecisionKind::kDecline,
                    std::string{pike::TrimAscii(feedback_.value)});
    }
    if (cancel) {
      writing_feedback_ = false;
      feedback_.Clear();
    } else {
      (void)HandleTextInputKey(
          feedback_, event, key_id, keys,
          {.allow_ctrl_u = true, .allow_ctrl_w = true, .allow_paste = true});
    }
  } else if (keys.MatchesKeyId(key_id, "tui.select.up")) {
    selected_ = StepIndex(selected_, options_.size(), -1);
  } else if (keys.MatchesKeyId(key_id, "tui.select.down")) {
    selected_ = StepIndex(selected_, options_.size(), 1);
  } else if (cancel) {
    return Answer(ToolApprovalDecisionKind::kDecline);
  } else if (confirm) {
    switch (options_[selected_].choice) {
      case Choice::kAllow:
        return Answer(ToolApprovalDecisionKind::kAccept);
      case Choice::kAllowForSession:
        return Answer(ToolApprovalDecisionKind::kAcceptForSession);
      case Choice::kDecline:
        return Answer(ToolApprovalDecisionKind::kDecline);
      case Choice::kDeclineWithFeedback:
        writing_feedback_ = true;
        break;
    }
  }
  return std::nullopt;
}

std::vector<std::string> ApprovalPrompt::Render(const Theme& theme,
                                                const KeybindingsManager& keys,
                                                int width, int rows,
                                                CursorPosition& cursor) {
  auto body = DescribeRequest(request_, theme, width);
  // One grant's label says it all. Longer ones scroll with the request, so
  // that they cannot push it off the screen.
  std::string for_session;
  if (const auto& grants = request_.proposed_session_grants; !grants.empty()) {
    for_session = RevealUntrusted(grants.front().label, false);
    if (grants.size() > 1 || VisibleWidth(for_session) > width - 2) {
      for_session = "Allow for this session (" + std::to_string(grants.size()) +
                    (grants.size() == 1 ? " scope" : " scopes") +
                    ", see above)";
      for (const auto& grant : grants) {
        AppendUntrusted(body, theme, "session scope: ", grant.label, width);
      }
    }
  }

  std::vector<std::string> answer;
  if (writing_feedback_) {
    answer.push_back(
        RenderInputLine(theme, theme.Fg(ThemeToken::kAccent, "feedback: "),
                        DisplayTextInput(feedback_), width, cursor));
    answer.push_back(theme.Dim(TruncateToWidth(
        KeyLabel(&keys, "tui.select.confirm", "Enter") + " declines, " +
            KeyLabel(&keys, "tui.select.cancel", "Esc") + " goes back",
        width)));
  } else {
    for (std::size_t i = 0; i < options_.size(); ++i) {
      const bool on = i == selected_;
      const std::string& text = options_[i].choice == Choice::kAllowForSession
                                    ? for_session
                                    : options_[i].text;
      answer.push_back(
          TruncateToWidth(Cursor(on, theme) + Label(on, text, theme), width));
    }
  }

  std::vector<std::string> out;
  std::string title =
      "Allow " + RevealUntrusted(request_.tool_name, false) +
      (request_.nested_in_codemode ? " (called by a script)?" : "?");
  out.push_back(theme.Bold(TruncateToWidth(title, width)));

  scroll_.Append(out, body, rows / 2 - 3 - static_cast<int>(answer.size()),
                 width, theme, keys);
  if (cursor.visible) cursor.row = static_cast<int>(out.size());
  out.insert(out.end(), answer.begin(), answer.end());
  return out;
}

}  // namespace pike::tui::detail
