#include "SessionHtmlExport.hpp"

#include "GeneratedId.hpp"
#include "JournalCodec.hpp"
#include "JournalInternal.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace detail {
namespace {

constexpr std::string_view kDefaultPageBg = "#18181e";
constexpr std::string_view kDefaultCardBg = "#22222b";
constexpr std::string_view kDefaultInfoBg = "#3c3728";

std::string_view TrimSpacesAndTabs(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

bool IsAsciiAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }

bool IsAsciiHex(char c) {
  return IsAsciiDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool IsSafeHexColor(std::string_view s) {
  if (s.size() < 4 || s.front() != '#') {
    return false;
  }
  const std::size_t hex_len = s.size() - 1;
  if (hex_len != 3 && hex_len != 4 && hex_len != 6 && hex_len != 8) {
    return false;
  }
  for (const char c : s.substr(1)) {
    if (!IsAsciiHex(c)) {
      return false;
    }
  }
  return true;
}

bool IsSafeNamedColor(std::string_view s) {
  if (s.size() < 3 || s.size() > 24) {
    return false;
  }
  for (const char c : s) {
    if (!IsAsciiAlpha(c)) {
      return false;
    }
  }
  return true;
}

bool IsAllowedColorFunction(std::string_view name) {
  return EqualsIgnoreCase(name, "rgb") || EqualsIgnoreCase(name, "rgba") ||
         EqualsIgnoreCase(name, "hsl") || EqualsIgnoreCase(name, "hsla") ||
         EqualsIgnoreCase(name, "oklch") || EqualsIgnoreCase(name, "oklab");
}

bool IsValidCssNumericToken(std::string_view tok) {
  if (tok.empty()) {
    return false;
  }
  std::size_t i = 0;
  if (tok[i] == '+' || tok[i] == '-') {
    ++i;
  }
  if (i >= tok.size()) {
    return false;
  }
  bool saw_digit = false;
  while (i < tok.size() && IsAsciiDigit(tok[i])) {
    saw_digit = true;
    ++i;
  }
  if (i < tok.size() && tok[i] == '.') {
    ++i;
    bool frac_digit = false;
    while (i < tok.size() && IsAsciiDigit(tok[i])) {
      frac_digit = true;
      ++i;
    }
    if (!frac_digit) {
      return false;
    }
    saw_digit = true;
  }
  if (!saw_digit) {
    return false;
  }
  const std::string_view unit = tok.substr(i);
  return unit.empty() || unit == "%" || EqualsIgnoreCase(unit, "deg") ||
         EqualsIgnoreCase(unit, "rad") || EqualsIgnoreCase(unit, "grad") ||
         EqualsIgnoreCase(unit, "turn");
}

bool IsSafeFunctionColor(std::string_view s) {
  const std::size_t open = s.find('(');
  if (open == std::string_view::npos || open == 0 || s.back() != ')') {
    return false;
  }
  const std::string_view fn_name = s.substr(0, open);
  if (!IsAllowedColorFunction(fn_name)) {
    return false;
  }
  const std::string_view body = s.substr(open + 1, s.size() - open - 2);
  if (body.find('(') != std::string_view::npos ||
      body.find(')') != std::string_view::npos ||
      body.find("/*") != std::string_view::npos ||
      body.find("*/") != std::string_view::npos) {
    return false;
  }

  std::size_t i = 0;
  while (i < body.size() && (body[i] == ' ' || body[i] == '\t')) {
    ++i;
  }
  int token_count = 0;
  int total_slashes = 0;
  while (i < body.size()) {
    if (token_count > 0) {
      bool saw_ws = false;
      int commas = 0;
      int slashes = 0;
      while (i < body.size() && (body[i] == ' ' || body[i] == '\t' ||
                                 body[i] == ',' || body[i] == '/')) {
        if (body[i] == ' ' || body[i] == '\t') {
          saw_ws = true;
        } else if (body[i] == ',') {
          ++commas;
        } else {
          ++slashes;
          ++total_slashes;
        }
        ++i;
      }
      if (i >= body.size()) {
        if (commas > 0 || slashes > 0) {
          return false;  // Trailing comma or slash.
        }
        break;
      }
      if (commas > 1 || slashes > 1 || (commas > 0 && slashes > 0) ||
          total_slashes > 1) {
        return false;
      }
      if (slashes > 0 && token_count != 3) {
        return false;
      }
      if (!saw_ws && commas == 0 && slashes == 0) {
        return false;
      }
    }
    if (token_count >= 4) {
      return false;
    }
    const std::size_t start = i;
    while (i < body.size() && body[i] != ' ' && body[i] != '\t' &&
           body[i] != ',' && body[i] != '/') {
      ++i;
    }
    if (!IsValidCssNumericToken(body.substr(start, i - start))) {
      return false;
    }
    ++token_count;
  }
  return token_count == 3 || token_count == 4;
}

std::string SanitizeCssColor(std::string_view raw, std::string_view fallback) {
  const std::string_view trimmed = TrimSpacesAndTabs(raw);
  if (trimmed.empty() || trimmed.size() > 64) {
    return std::string{fallback};
  }
  if (IsSafeHexColor(trimmed) || IsSafeNamedColor(trimmed) ||
      IsSafeFunctionColor(trimmed)) {
    return std::string{trimmed};
  }
  return std::string{fallback};
}

std::string FileTimestamp(std::string_view iso_timestamp) {
  std::string out;
  out.reserve(iso_timestamp.size());
  for (const char c : iso_timestamp) {
    out.push_back((c == ':' || c == '.') ? '-' : c);
  }
  return out;
}

Status WriteHtmlFileTruncate(const std::string& path,
                             std::string_view content) {
  const std::filesystem::path parent =
      std::filesystem::path{path}.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "cannot create export directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot write html export '" + path +
                                         "': " + std::strerror(errno));
  }
  std::size_t written = 0;
  Status status = Ok();
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      status = Fail(ErrorCode::kIoError, "failed writing html export '" + path +
                                             "': " + std::strerror(errno));
      break;
    }
    written += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return status;
}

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

std::string RenderHtmlDocument(
    const SessionHeader& header, const std::vector<HistoryEntry>& entries,
    std::string_view leaf_id, std::string_view system_prompt,
    const std::optional<HtmlExportColors>& theme_colors) {
  const std::string page_bg =
      theme_colors.has_value()
          ? SanitizeCssColor(theme_colors->page_bg, kDefaultPageBg)
          : std::string{kDefaultPageBg};
  const std::string card_bg =
      theme_colors.has_value()
          ? SanitizeCssColor(theme_colors->card_bg, kDefaultCardBg)
          : std::string{kDefaultCardBg};
  const std::string info_bg =
      theme_colors.has_value()
          ? SanitizeCssColor(theme_colors->info_bg, kDefaultInfoBg)
          : std::string{kDefaultInfoBg};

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
      ":root{--body-bg:" +
      page_bg + ";--container-bg:" + card_bg + ";--info-bg:" + info_bg +
      ";}\n"
      "body{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;"
      "background:var(--body-bg);color:#e6e6eb;margin:0;padding:24px;"
      "line-height:1.5;}\n"
      ".container{max-width:960px;margin:0 auto;}\n"
      ".header{background:var(--info-bg);border-bottom:1px solid #333;"
      "border-radius:6px;padding:12px 16px;margin-bottom:20px;}\n"
      ".meta{color:#9a9aa6;font-size:0.9em;}\n"
      ".entry{background:var(--container-bg);border:1px solid #323240;"
      "border-radius:6px;padding:12px 16px;margin-bottom:12px;}\n"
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

Result<std::string> ExportSessionToHtml(
    const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
    std::string_view leaf_id, std::string_view system_prompt,
    std::string_view cwd, std::string_view output_path,
    const std::optional<HtmlExportColors>& theme_colors) {
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string html = detail::RenderHtmlDocument(
      header, all_entries, leaf_id, system_prompt, theme_colors);
  const std::string resolved_cwd =
      cwd.empty() ? detail::CurrentWorkingDirectory() : std::string{cwd};
  std::string dest;
  if (!output_path.empty()) {
    dest = detail::NormalizePath(output_path, resolved_cwd);
  } else {
    const std::string base =
        header.id.empty() ? detail::FileTimestamp(ts) : header.id;
    dest =
        detail::NormalizePath("pike-session-" + base + ".html", resolved_cwd);
  }
  PIKE_TRY(detail::WriteHtmlFileTruncate(dest, html));
  return dest;
}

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
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        LoadSessionFile(resolved_input, resolved_cwd));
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
  return ExportSessionToHtml(snapshot.header, entries, leaf_id, {},
                             resolved_cwd, output_path);
}

}  // namespace pike::session
