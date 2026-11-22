#include "SessionHtmlExport.hpp"

#include "JournalCodec.hpp"
#include "JournalInternal.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace detail {
namespace {

std::string EscapeHtml(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&#39;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string Base64Encode(std::string_view input) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 3 <= input.size()) {
    const std::uint32_t v =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i]))
         << 16U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1]))
         << 8U) |
        static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 2]));
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back(kTable[(v >> 6U) & 0x3FU]);
    out.push_back(kTable[v & 0x3FU]);
    i += 3;
  }
  const std::size_t rem = input.size() - i;
  if (rem == 1) {
    const std::uint32_t v =
        static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])) << 16U;
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const std::uint32_t v =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i]))
         << 16U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1]))
         << 8U);
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back(kTable[(v >> 6U) & 0x3FU]);
    out.push_back('=');
  }
  return out;
}

void AppendAssistantHtml(std::string& html, const AssistantTurnRecord& rec) {
  html += "<div class=\"entry\"><div class=\"role role-assistant\">Assistant";
  if (!rec.model.empty()) {
    html += " (" + EscapeHtml(rec.model) + ")";
  }
  if (rec.stop_reason == "aborted" || rec.stop_reason == "error") {
    html += " [" + EscapeHtml(rec.stop_reason) + "]";
  }
  html += "</div>";
  if (!rec.reasoning.empty()) {
    html += "<details><summary>Thinking</summary><pre>";
    html += EscapeHtml(rec.reasoning);
    html += "</pre></details>";
  }
  if (!rec.text.empty()) {
    html += "<pre>" + EscapeHtml(rec.text) + "</pre>";
  }
  for (const ToolCallRecord& call : rec.tool_calls) {
    html += "<pre>toolCall: " + EscapeHtml(call.name) + "(" +
            EscapeHtml(call.arguments) + ")</pre>";
  }
  if (!rec.error_message.empty()) {
    html += "<pre>Error: " + EscapeHtml(rec.error_message) + "</pre>";
  }
  html += "</div>\n";
}

void AppendEntryHtml(std::string& html, const ConversationRecord& record) {
  std::visit(
      [&html](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          html += "<div class=\"entry\"><div class=\"role\">User</div><pre>";
          html += EscapeHtml(rec.text);
          html += "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          AppendAssistantHtml(html, rec);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          html += "<div class=\"entry\"><div class=\"role role-tool\">Tool: " +
                  EscapeHtml(rec.tool_name) +
                  (rec.success ? " (ok)" : " (error)") + "</div><pre>" +
                  EscapeHtml(rec.content) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          html += "<div class=\"entry\"><div class=\"role role-bash\">Bash: " +
                  EscapeHtml(rec.command) + "</div><pre>" +
                  EscapeHtml(rec.output) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          html +=
              "<div class=\"entry\"><div class=\"role "
              "role-summary\">Compaction Summary</div><pre>" +
              EscapeHtml(rec.summary) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          html +=
              "<div class=\"entry\"><div class=\"role "
              "role-summary\">Branch Summary</div><pre>" +
              EscapeHtml(rec.summary) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          if (rec.display) {
            html += "<div class=\"entry\"><div class=\"role\">" +
                    EscapeHtml(rec.custom_type) + "</div><pre>" +
                    EscapeHtml(rec.content_text) + "</pre></div>\n";
          }
        } else if constexpr (std::is_same_v<T, SystemMessageRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, ContextEditRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CustomEntryRecord> ||
                             std::is_same_v<T, UnknownEntryRecord>) {
          // Metadata/state entries stay embedded in session-data payload.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

}  // namespace

std::string RenderHtmlDocument(const SessionHeader& header,
                               const std::vector<HistoryEntry>& entries,
                               std::string_view leaf_id,
                               std::string_view system_prompt) {
  std::string session_data_json = "{\"header\":";
  session_data_json += SerializeHeaderLine(header);
  session_data_json += ",\"entries\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) {
      session_data_json.push_back(',');
    }
    session_data_json +=
        SerializeEntryLine(entries[i].id, entries[i].parent_id,
                           entries[i].timestamp, entries[i].record);
  }
  session_data_json += "],\"leafId\":";
  if (leaf_id.empty()) {
    session_data_json += "null";
  } else {
    AppendJsonString(session_data_json, leaf_id);
  }
  if (!system_prompt.empty()) {
    session_data_json += ",\"systemPrompt\":";
    AppendJsonString(session_data_json, system_prompt);
  }
  session_data_json.push_back('}');

  std::string session_name;
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (const auto* info = std::get_if<SessionInfoRecord>(&it->record)) {
      if (info->name.has_value()) {
        session_name = SanitizeSessionName(*info->name);
      }
      break;
    }
  }

  std::string html;
  html.reserve(4096 + entries.size() * 256);
  html +=
      "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n"
      "<meta charset=\"UTF-8\">\n"
      "<meta name=\"viewport\" content=\"width=device-width, "
      "initial-scale=1.0\">\n"
      "<title>Pike Session - ";
  html += EscapeHtml(session_name.empty() ? header.id : session_name);
  html +=
      "</title>\n"
      "<style>\n"
      "body{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;"
      "background:#18181e;color:#e6e6eb;margin:0;padding:24px;line-height:1.5;}"
      "\n"
      ".container{max-width:960px;margin:0 auto;}\n"
      ".header{border-bottom:1px solid #333;padding-bottom:12px;"
      "margin-bottom:20px;}\n"
      ".meta{color:#9a9aa6;font-size:0.9em;}\n"
      ".entry{background:#22222b;border:1px solid #323240;border-radius:6px;"
      "padding:12px 16px;margin-bottom:12px;}\n"
      ".role{font-weight:bold;color:#7cc7ff;margin-bottom:6px;}\n"
      ".role-assistant{color:#8be9a8;}\n"
      ".role-tool{color:#f2c97d;}\n"
      ".role-bash{color:#d5a6ff;}\n"
      ".role-summary{color:#ffb86c;}\n"
      "pre{white-space:pre-wrap;word-break:break-word;margin:6px 0 0 0;}\n"
      "</style>\n</head>\n<body>\n<div class=\"container\">\n<div "
      "class=\"header\">\n<h1>";
  html += EscapeHtml(session_name.empty() ? "Pike Session" : session_name);
  html += "</h1>\n<div class=\"meta\">ID: ";
  html += EscapeHtml(header.id);
  if (!header.cwd.empty()) {
    html += " &middot; CWD: ";
    html += EscapeHtml(header.cwd);
  }
  if (!header.timestamp.empty()) {
    html += " &middot; Created: ";
    html += EscapeHtml(header.timestamp);
  }
  if (!header.parent_session.empty()) {
    html += " &middot; Parent: ";
    html += EscapeHtml(header.parent_session);
  }
  html += "</div>\n</div>\n";

  for (const HistoryEntry& entry : entries) {
    AppendEntryHtml(html, entry.record);
  }

  html += "</div>\n<script id=\"session-data\" type=\"application/base64\">";
  html += Base64Encode(session_data_json);
  html += "</script>\n</body>\n</html>\n";
  return html;
}

}  // namespace detail

Result<std::string> ExportSessionFileToHtml(std::string_view input_path,
                                            std::string_view output_path,
                                            std::string_view cwd) {
  if (input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "export input session file path must not be empty");
  }
  const std::string resolved_cwd =
      cwd.empty() ? detail::CurrentWorkingDirectory() : std::string{cwd};
  const std::string resolved_input =
      detail::NormalizePath(input_path, resolved_cwd);
  JournalWriter writer = JournalWriter::InMemory(resolved_cwd);
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        writer.LoadSessionFile(resolved_input));
  std::vector<HistoryEntry> entries;
  entries.reserve(snapshot.records.size());
  std::string leaf_id;
  for (StoredRecord& rec : snapshot.records) {
    leaf_id = rec.id;
    entries.push_back(HistoryEntry{
        .id = std::move(rec.id),
        .parent_id = std::move(rec.parent_id),
        .timestamp = std::move(rec.timestamp),
        .record = std::move(rec.record),
    });
  }
  return writer.ExportToHtml(snapshot.header, entries, leaf_id, {},
                             output_path);
}

}  // namespace pike::session
