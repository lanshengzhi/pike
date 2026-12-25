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

// Wraps untrusted text behind `prefix`. Every further line is indented as far
// as the prefix, so the text cannot pass for another line of the prompt.
void AppendUntrusted(std::vector<std::string>& out, const Theme& theme,
                     std::string_view prefix, std::string_view text, int width,
                     ThemeToken color) {
  const int indent = std::min(VisibleWidth(prefix), std::max(0, width - 8));
  const auto lines =
      WrapAnsiText(SanitizeUntrustedOutput(text), std::max(1, width - indent));
  const std::string hanging(static_cast<std::size_t>(indent), ' ');
  for (std::size_t i = 0; i < std::max<std::size_t>(1, lines.size()); ++i) {
    const std::string head =
        i == 0
            ? theme.Fg(ThemeToken::kMuted, TruncateToWidth(prefix, indent, ""))
            : hanging;
    out.push_back(
        head + (i < lines.size() ? theme.Fg(color, lines[i]) : std::string{}));
  }
}

void AppendArguments(std::vector<std::string>& out, const Theme& theme,
                     const ToolApprovalRequest& request, int width,
                     std::string_view skip) {
  const auto parsed = pike::json::Parse(request.arguments_json);
  const pike::json::Object* args = parsed ? parsed->AsObject() : nullptr;
  if (args == nullptr) {
    if (!request.arguments_json.empty()) {
      AppendUntrusted(out, theme, "arguments: ", request.arguments_json, width,
                      ThemeToken::kText);
    }
    return;
  }
  for (const auto& [name, value] : *args) {
    if (name == skip) continue;
    const std::string* text = value.AsString();
    AppendUntrusted(out, theme, SanitizeUntrustedOneLine(name) + ": ",
                    text != nullptr ? *text : pike::json::Write(value), width,
                    ThemeToken::kText);
  }
}

// What the operator needs to decide: the reason, then the whole command, or
// the paths, or the arguments.
std::vector<std::string> DescribeRequest(const ToolApprovalRequest& request,
                                         const Theme& theme, int width) {
  std::vector<std::string> out;
  if (!request.reason.empty()) {
    AppendUntrusted(out, theme, "reason: ", request.reason, width,
                    ThemeToken::kText);
  }
  if (!request.command.empty()) {
    AppendUntrusted(out, theme, "$ ", request.command, width,
                    ThemeToken::kText);
    AppendArguments(out, theme, request, width, "command");
    return out;
  }
  for (const std::string& path : request.target_paths) {
    const bool outside = std::ranges::find(request.outside_root_paths, path) !=
                         request.outside_root_paths.end();
    AppendUntrusted(out, theme,
                    outside ? "outside the workspace: " : "path: ", path, width,
                    outside ? ThemeToken::kWarning : ThemeToken::kText);
  }
  // The transcript shows the arguments of a direct call, but not of a call
  // made by a script.
  if (request.target_paths.empty() ||
      (request.nested_in_codemode && !request.read_only)) {
    AppendArguments(out, theme, request, width, {});
  }
  return out;
}

std::string GrantScope(const ToolApprovalRequest& request) {
  std::vector<std::string> labels;
  for (const auto& grant : request.proposed_session_grants) {
    labels.push_back(SanitizeUntrustedOneLine(grant.label));
  }
  return JoinStrings(labels, "; ");
}

}  // namespace

bool ApprovalPrompt::Follow(const pike::session::ReadModelBase& base) {
  const pike::session::PendingInteraction* open = nullptr;
  if (!base.pending_interactions.empty() &&
      std::holds_alternative<pike::session::ToolApprovalInteraction>(
          base.pending_interactions.front().payload)) {
    open = &base.pending_interactions.front();
  }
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
    options_.push_back({Choice::kAllowForSession, GrantScope(request_)});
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
  if (keys.MatchesKeyId(key_id, "tui.select.page_up")) {
    scroll_ -= page_;  // Render clamps it.
  } else if (keys.MatchesKeyId(key_id, "tui.select.page_down")) {
    scroll_ += page_;
  } else if (writing_feedback_) {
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
  std::vector<std::string> answer;
  if (writing_feedback_) {
    // Keep the end of a long line visible: that is where the typing is.
    const std::string prefix = "feedback: ";
    std::string text = DisplayTextInput(feedback_);
    const int room = std::max(1, width - VisibleWidth(prefix) - 1);
    if (const int w = VisibleWidth(text); w > room) {
      text = SliceByColumn(text, w - room, w).text;
    }
    cursor = {.visible = true,
              .row = 0,
              .col = VisibleWidth(prefix) + VisibleWidth(text)};
    answer.push_back(theme.Fg(ThemeToken::kAccent, prefix) + text +
                     theme.Inverse(" "));
    answer.push_back(theme.Dim(TruncateToWidth(
        KeyLabel(&keys, "tui.select.confirm", "Enter") + " declines, " +
            KeyLabel(&keys, "tui.select.cancel", "Esc") + " goes back",
        width)));
  } else {
    for (std::size_t i = 0; i < options_.size(); ++i) {
      const bool on = i == selected_;
      const auto lines = WrapAnsiText(options_[i].text, std::max(1, width - 2));
      for (std::size_t l = 0; l < lines.size(); ++l) {
        answer.push_back((l == 0 ? Cursor(on, theme) : std::string{"  "}) +
                         Label(on, lines[l], theme));
      }
    }
  }

  std::vector<std::string> out;
  std::string title =
      "Allow " + SanitizeUntrustedOneLine(request_.tool_name) +
      (request_.nested_in_codemode ? " (called by a script)?" : "?");
  out.push_back(theme.Bold(TruncateToWidth(title, width)));

  const auto body = DescribeRequest(request_, theme, width);
  const int total = static_cast<int>(body.size());
  const int room = std::max(1, rows / 2 - 3 - static_cast<int>(answer.size()));
  const int shown = total <= room ? total : std::max(1, room - 1);
  page_ = shown;
  scroll_ = std::clamp(scroll_, 0, total - shown);
  out.insert(out.end(), body.begin() + scroll_, body.begin() + scroll_ + shown);
  if (shown < total) {
    out.push_back(
        theme.Fg(ThemeToken::kWarning,
                 TruncateToWidth(
                     std::to_string(total - shown) + " lines hidden (" +
                         std::to_string(scroll_) + " above, " +
                         std::to_string(total - shown - scroll_) + " below), " +
                         KeyLabel(&keys, "tui.select.page_up", "PageUp") + "/" +
                         KeyLabel(&keys, "tui.select.page_down", "PageDown") +
                         " to scroll",
                     width)));
  }
  if (cursor.visible) cursor.row = static_cast<int>(out.size());
  out.insert(out.end(), answer.begin(), answer.end());
  return out;
}

}  // namespace pike::tui::detail
