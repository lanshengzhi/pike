#include "SessionHtmlExport.hpp"

#include "SessionExportHtmlAssets.hpp"
#include "pike/session/internal/PromptPrefix.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Zlib.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pike::session::html_export_detail {

using pike::json::Writer;

struct Rgb {
  int r{0};
  int g{0};
  int b{0};
};

constexpr auto kDefaultDarkColors =
    std::to_array<std::pair<std::string_view, std::string_view>>({
        {"accent", "#8abeb7"},
        {"border", "#5f87ff"},
        {"borderAccent", "#00d7ff"},
        {"borderMuted", "#505050"},
        {"success", "#b5bd68"},
        {"error", "#cc6666"},
        {"warning", "#ffff00"},
        {"muted", "#808080"},
        {"dim", "#666666"},
        {"text", "#d4d4d4"},
        {"thinkingText", "#808080"},
        {"userMessageBg", "#3c3c3c"},
        {"userMessageText", "#d4d4d4"},
        {"customMessageBg", "#2d2d30"},
        {"customMessageText", "#b0b0b0"},
        {"customMessageLabel", "#808080"},
        {"toolPendingBg", "#282832"},
        {"toolSuccessBg", "#283228"},
        {"toolErrorBg", "#3c2828"},
        {"toolTitle", "#d4d4d4"},
        {"toolOutput", "#808080"},
        {"mdHeading", "#ffff00"},
        {"mdLink", "#81a2be"},
        {"mdLinkUrl", "#666666"},
        {"mdCode", "#8abeb7"},
        {"mdCodeBlock", "#b5bd68"},
        {"mdCodeBlockBorder", "#808080"},
        {"mdQuote", "#808080"},
        {"mdQuoteBorder", "#808080"},
        {"mdHr", "#808080"},
        {"mdListBullet", "#8abeb7"},
        {"toolDiffAdded", "#b5bd68"},
        {"toolDiffRemoved", "#cc6666"},
        {"toolDiffContext", "#808080"},
        {"syntaxComment", "#6a9955"},
        {"syntaxKeyword", "#569cd6"},
        {"syntaxFunction", "#dcdcaa"},
        {"syntaxVariable", "#9cdcfe"},
        {"syntaxString", "#ce9178"},
        {"syntaxNumber", "#b5cea8"},
        {"syntaxType", "#4ec9b0"},
        {"syntaxOperator", "#d4d4d4"},
        {"syntaxPunctuation", "#d4d4d4"},
        {"thinkingOff", "#505050"},
        {"thinkingMinimal", "#6e6e6e"},
        {"thinkingLow", "#5f87af"},
        {"thinkingMedium", "#81a2be"},
        {"thinkingHigh", "#b294bb"},
        {"thinkingXhigh", "#d183e8"},
        {"thinkingMax", "#ff5fff"},
        {"bashMode", "#b5bd68"},
    });

[[nodiscard]] std::optional<pike::json::Object> ParseJsonObject(
    std::string_view raw) {
  if (auto parsed = pike::json::Parse(raw); parsed.has_value()) {
    if (const auto* obj = parsed->AsObject()) return *obj;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<Rgb> ParseHexColor(std::string_view hex) noexcept {
  if (hex.size() != 4 && hex.size() != 7) return std::nullopt;
  if (hex.front() != '#') return std::nullopt;
  if (hex.size() == 4) {
    const int r = pike::HexDigitValue(hex[1]);
    const int g = pike::HexDigitValue(hex[2]);
    const int b = pike::HexDigitValue(hex[3]);
    if (r < 0 || g < 0 || b < 0) return std::nullopt;
    return Rgb{r * 17, g * 17, b * 17};
  }
  const int r1 = pike::HexDigitValue(hex[1]), r2 = pike::HexDigitValue(hex[2]);
  const int g1 = pike::HexDigitValue(hex[3]), g2 = pike::HexDigitValue(hex[4]);
  const int b1 = pike::HexDigitValue(hex[5]), b2 = pike::HexDigitValue(hex[6]);
  if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) {
    return std::nullopt;
  }
  return Rgb{r1 * 16 + r2, g1 * 16 + g2, b1 * 16 + b2};
}

[[nodiscard]] std::string FormatHexColor(Rgb c) {
  std::array<char, 8> buf{};
  std::snprintf(buf.data(), buf.size(), "#%02x%02x%02x",
                std::clamp(c.r, 0, 255), std::clamp(c.g, 0, 255),
                std::clamp(c.b, 0, 255));
  return std::string{buf.data()};
}

// Blend toward white on light user bubbles and toward black on dark ones so
// page, card, and info backgrounds stay readable.
[[nodiscard]] std::string MixHexColor(Rgb base, Rgb target, double weight) {
  return FormatHexColor(Rgb{
      static_cast<int>(
          std::lround(base.r * weight + target.r * (1.0 - weight))),
      static_cast<int>(
          std::lround(base.g * weight + target.g * (1.0 - weight))),
      static_cast<int>(
          std::lround(base.b * weight + target.b * (1.0 - weight))),
  });
}

[[nodiscard]] double RelativeLuminance(Rgb c) noexcept {
  return (c.r * 299 + c.g * 587 + c.b * 114) / 1000.0;
}

void ReplaceAll(std::string& text, std::string_view needle,
                std::string_view replacement) {
  if (needle.empty()) return;
  std::size_t pos = 0;
  while ((pos = text.find(needle, pos)) != std::string::npos) {
    text.replace(pos, needle.size(), replacement);
    pos += replacement.size();
  }
}

[[nodiscard]] std::string BuildThemeVars(const ExportSessionTheme& theme,
                                         std::string* body_bg,
                                         std::string* container_bg,
                                         std::string* info_bg) {
  std::map<std::string, std::string, std::less<>> resolved;
  for (const auto& [name, fallback] : kDefaultDarkColors) {
    const auto it = theme.colors.find(name);
    if (it != theme.colors.end() && !TrimAscii(it->second).empty()) {
      resolved[std::string{name}] = it->second;
    } else {
      resolved[std::string{name}] = std::string{fallback};
    }
  }

  const auto user_bg_it = resolved.find("userMessageBg");
  const Rgb user_bg =
      (user_bg_it != resolved.end() ? ParseHexColor(user_bg_it->second)
                                    : std::nullopt)
          .value_or(Rgb{60, 60, 60});
  const bool light = RelativeLuminance(user_bg) > 128.0;
  const Rgb target = light ? Rgb{255, 255, 255} : Rgb{0, 0, 0};
  const std::string derived_page =
      MixHexColor(user_bg, target, light ? 0.78 : 0.60);
  const std::string derived_card =
      MixHexColor(user_bg, target, light ? 0.84 : 0.70);
  const std::string derived_info =
      MixHexColor(user_bg, target, light ? 0.90 : 0.82);

  *body_bg = theme.page_bg && !TrimAscii(*theme.page_bg).empty()
                 ? *theme.page_bg
                 : derived_page;
  *container_bg = theme.card_bg && !TrimAscii(*theme.card_bg).empty()
                      ? *theme.card_bg
                      : derived_card;
  *info_bg = theme.info_bg && !TrimAscii(*theme.info_bg).empty()
                 ? *theme.info_bg
                 : derived_info;

  std::string out;
  for (const auto& [name, color] : resolved) {
    if (!out.empty()) out += "\n      ";
    out += "--";
    out += name;
    out += ": ";
    out += color;
    out += ";";
  }
  return out;
}

void WriteToolSchema(Writer& w, const pike::ai::ToolSchema& tool) {
  w.BeginObject();
  w.Field("name", tool.name);
  w.Field("description", tool.description);
  if (!tool.parameters_json.empty()) {
    w.RawField("parameters", tool.parameters_json);
  } else {
    w.RawField("parameters", R"({"type":"object","properties":{}})");
  }
  w.EndObject();
}

void WriteUsage(Writer& w, const pike::ai::TokenUsage& usage) {
  w.BeginObject();
  w.Field("input", usage.input);
  w.Field("output", usage.output);
  w.Field("cacheRead", usage.cache_read);
  w.Field("cacheWrite", usage.cache_write);
  if (usage.cache_write_1h.has_value()) {
    w.Field("cacheWrite1h", *usage.cache_write_1h);
  }
  if (usage.reasoning.has_value()) {
    w.Field("reasoning", *usage.reasoning);
  }
  w.Field("totalTokens", usage.total_tokens);
  if (usage.cost.has_value()) {
    w.Key("cost");
    w.BeginObject();
    w.Field("input", usage.cost->input);
    w.Field("output", usage.cost->output);
    w.Field("cacheRead", usage.cost->cache_read);
    w.Field("cacheWrite", usage.cost->cache_write);
    w.Field("total", usage.cost->total);
    w.EndObject();
  }
  w.EndObject();
}

void WriteImageBlock(Writer& w, std::string_view base64_data,
                     std::string_view mime_type) {
  w.BeginObject();
  w.Field("type", "image");
  w.Field("data", base64_data);
  w.Field("mimeType", mime_type.empty() ? "image/png" : mime_type);
  w.EndObject();
}

void WriteAttachment(Writer& w, const pike::MediaRef& media,
                     const MediaBlobStore* media_blobs) {
  if (media_blobs != nullptr && media.mime_type.starts_with("image/") &&
      !media.sha256.empty()) {
    if (auto bytes = media_blobs->ReadBytes(media.sha256); bytes.has_value()) {
      WriteImageBlock(w,
                      Base64Encode(std::span<const std::uint8_t>{
                          reinterpret_cast<const std::uint8_t*>(bytes->data()),
                          bytes->size()}),
                      media.mime_type);
      return;
    }
  }
  w.BeginObject();
  w.Field("type", "text");
  w.Field("text",
          "[Attachment: " +
              (media.filename.empty() ? media.mime_type : media.filename) +
              "]");
  w.EndObject();
}

void WriteContentBlock(Writer& w, const pike::ai::ContentBlock& block) {
  std::visit(
      [&](const auto& b) {
        using B = std::decay_t<decltype(b)>;
        if constexpr (std::is_same_v<B, pike::ai::TextBlock>) {
          w.BeginObject();
          w.Field("type", "text");
          w.Field("text", b.text);
          w.EndObject();
        } else if constexpr (std::is_same_v<B, pike::ai::ImageBlock>) {
          WriteImageBlock(w, b.data, b.mime_type);
        } else {
          w.BeginObject();
          w.Field("type", "text");
          w.Field("text", "[Document: " +
                              (b.filename.empty() ? b.media_type : b.filename) +
                              "]");
          w.EndObject();
        }
      },
      block);
}

void WriteUserContent(Writer& w, const UserPromptRecord& rec,
                      const MediaBlobStore* media_blobs) {
  w.BeginArray();
  const std::string_view text = !rec.expanded_text.empty()
                                    ? std::string_view{rec.expanded_text}
                                    : std::string_view{rec.text};
  if (!text.empty() || rec.attachments.empty()) {
    w.BeginObject();
    w.Field("type", "text");
    w.Field("text", text);
    w.EndObject();
  }
  for (const auto& block : rec.content_blocks) {
    WriteContentBlock(w, block);
  }
  for (const auto& media : rec.attachments) {
    WriteAttachment(w, media, media_blobs);
  }
  w.EndArray();
}

void WriteToolCallBlock(Writer& w, std::string_view id, std::string_view name,
                        std::string_view arguments_json) {
  w.BeginObject();
  w.Field("type", "toolCall");
  w.Field("id", id);
  w.Field("name", name);
  if (auto parsed = ParseJsonObject(arguments_json); parsed.has_value()) {
    w.Field("arguments", *parsed);
  } else {
    w.RawField("arguments", "{}");
  }
  w.EndObject();
}

void WriteAssistantContent(Writer& w, const AssistantTurnRecord& rec) {
  w.BeginArray();
  if (!rec.blocks.empty()) {
    for (const auto& block : rec.blocks) {
      std::visit(
          [&](const auto& b) {
            using B = std::decay_t<decltype(b)>;
            if constexpr (std::is_same_v<B, pike::ai::TextBlock>) {
              w.BeginObject();
              w.Field("type", "text");
              w.Field("text", b.text);
              w.EndObject();
            } else if constexpr (std::is_same_v<B, pike::ai::ThinkingBlock>) {
              w.BeginObject();
              w.Field("type", "thinking");
              w.Field("thinking", b.thinking);
              w.EndObject();
            } else {
              WriteToolCallBlock(w, b.id, b.name, b.input_json);
            }
          },
          block);
    }
  } else {
    if (!rec.reasoning.empty()) {
      w.BeginObject();
      w.Field("type", "thinking");
      w.Field("thinking", rec.reasoning);
      w.EndObject();
    }
    if (!rec.text.empty()) {
      w.BeginObject();
      w.Field("type", "text");
      w.Field("text", rec.text);
      w.EndObject();
    }
    for (const auto& call : rec.tool_calls) {
      WriteToolCallBlock(w, call.id, call.name, call.arguments);
    }
  }
  w.EndArray();
}

void WriteToolResultContent(Writer& w, const ToolExecutionRecord& rec) {
  w.BeginArray();
  if (!rec.content_blocks.empty()) {
    for (const auto& block : rec.content_blocks) {
      WriteContentBlock(w, block);
    }
  } else if (!rec.content.empty() || rec.error_message.empty()) {
    w.BeginObject();
    w.Field("type", "text");
    w.Field("text", rec.content);
    w.EndObject();
  }
  if (!rec.error_message.empty()) {
    w.BeginObject();
    w.Field("type", "text");
    w.Field("text", rec.error_message);
    w.EndObject();
  }
  w.EndArray();
}

void WriteToolResultDetails(Writer& w, const ToolExecutionRecord& rec) {
  w.BeginObject();
  bool has_exit_code = false;
  bool has_spill_path = false;
  if (const auto obj = ParseJsonObject(rec.details_json); obj.has_value()) {
    for (const auto& [key, value] : *obj) {
      w.Field(key, value);
    }
    if (const auto it = obj->find("exit_code"); it != obj->end()) {
      w.Field("exitCode", it->second);
      has_exit_code = true;
    }
    if (const auto it = obj->find("first_changed_line"); it != obj->end()) {
      w.Field("firstChangedLine", it->second);
    }
    if (const auto it = obj->find("spill_path"); it != obj->end()) {
      w.Field("fullOutputPath", it->second);
      has_spill_path = true;
    }
  }
  if (!has_exit_code && rec.tool_name != "bash") {
    w.Field("exitCode", rec.success ? 0 : 1);
  }
  if (!has_spill_path && !rec.spilled_output_path.empty()) {
    w.Field("fullOutputPath", rec.spilled_output_path);
  }
  w.EndObject();
}

void WriteToolExecutionMessage(Writer& w, const ToolExecutionRecord& rec,
                               std::string_view timestamp) {
  w.Field("role", "toolResult");
  w.Field("toolCallId", rec.tool_call_id);
  w.Field("toolName", rec.tool_name);
  w.Key("content");
  WriteToolResultContent(w, rec);
  w.Field("isError", !rec.success);
  w.Key("details");
  WriteToolResultDetails(w, rec);
  w.Field("timestamp", timestamp);
}

void WriteUserBashMessage(Writer& w, const UserBashRecord& rec,
                          std::string_view timestamp) {
  w.Field("role", "bashExecution");
  w.Field("command", rec.command);
  w.Field("output", rec.output);
  w.NullableField("exitCode", rec.exit_code);
  w.OptField("signal", rec.signal);
  w.OptField("executionStop", rec.execution_stop);
  w.Field("cancelled", rec.cancelled);
  w.Field("truncated", rec.truncated);
  if (!rec.full_output_path.empty()) {
    w.Field("fullOutputPath", rec.full_output_path);
  }
  w.Field("timestamp", timestamp);
}

void WriteSystemMessage(
    Writer& w, std::string_view content,
    std::span<const pike::config::SystemPromptSectionDelta> sections,
    const std::vector<pike::ai::ToolSchema>* tools) {
  w.Field("role", "system");
  w.BeginArray("content");
  if (!content.empty() || sections.empty()) {
    w.BeginObject();
    w.Field("type", "text");
    w.Field("text", content);
    w.EndObject();
  }
  w.EndArray();
  if (!sections.empty()) {
    w.Key("sections");
    w.BeginObject();
    for (const auto& s : sections) {
      if (s.value.has_value()) {
        w.Field(s.name, *s.value);
      } else {
        w.NullField(s.name);
      }
    }
    w.EndObject();
  }
  if (tools != nullptr && !tools->empty()) {
    w.BeginArray("toolsAdded");
    for (const auto& tool : *tools) WriteToolSchema(w, tool);
    w.EndArray();
  }
}

void WriteRuntimeContextDeltaMessage(Writer& w,
                                     const RuntimeContextDeltaRecord& rec) {
  const auto* delta = rec.tool_selection ? &*rec.tool_selection : nullptr;
  WriteSystemMessage(w, FormatContextDeltaNote(rec), rec.sections,
                     delta ? &delta->added : nullptr);
  if (delta == nullptr || delta->removed.empty()) return;
  w.BeginArray("toolsRemoved");
  for (const auto& name : delta->removed) {
    w.BeginObject();
    w.Field("name", name);
    w.EndObject();
  }
  w.EndArray();
}

void WriteAssistantMessage(Writer& w, const AssistantTurnRecord& rec,
                           std::string_view timestamp) {
  w.Field("role", "assistant");
  w.Key("content");
  WriteAssistantContent(w, rec);
  if (!rec.provider.empty()) w.Field("provider", rec.provider);
  if (!rec.model.empty()) w.Field("model", rec.model);
  w.Field("stopReason", rec.stop_reason);
  if (!rec.error_message.empty()) {
    w.Field("errorMessage", rec.error_message);
  }
  if (rec.usage.has_value()) {
    w.Key("usage");
    WriteUsage(w, *rec.usage);
  }
  w.Field("timestamp", timestamp);
}

void WriteCustomMessageFields(Writer& w, const CustomMessageRecord& rec) {
  w.Field("customType", rec.custom_type);
  if (!rec.content_blocks.empty()) {
    w.Key("content");
    w.BeginArray();
    for (const auto& block : rec.content_blocks) {
      WriteContentBlock(w, block);
    }
    w.EndArray();
  } else {
    w.Field("content", rec.text);
  }
  w.Field("display", rec.display);
  if (auto details = ParseJsonObject(rec.details_json); details.has_value()) {
    w.Field("details", *details);
  }
}

void WriteRecordPayload(Writer& w, const ConversationRecord& record,
                        std::string_view timestamp,
                        const MediaBlobStore* media_blobs) {
  std::visit(
      [&](const auto& rec) {
        using R = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<R, SessionGenesisRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          std::vector<pike::config::SystemPromptSectionDelta> sections;
          sections.reserve(rec.sections.size());
          for (const auto& s : rec.sections) {
            sections.push_back({.name = s.name, .value = s.text});
          }
          WriteSystemMessage(w, rec.content, sections, &rec.frozen_tools);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, RuntimeContextDeltaRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          WriteRuntimeContextDeltaMessage(w, rec);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, UserPromptRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          w.Field("role", "user");
          w.Key("content");
          WriteUserContent(w, rec, media_blobs);
          w.Field("timestamp", timestamp);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, AssistantTurnRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          WriteAssistantMessage(w, rec, timestamp);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, ToolExecutionRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          WriteToolExecutionMessage(w, rec, timestamp);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, UserBashRecord>) {
          w.Field("type", "message");
          w.Key("message");
          w.BeginObject();
          WriteUserBashMessage(w, rec, timestamp);
          w.EndObject();
        } else if constexpr (std::is_same_v<R, CustomMessageRecord>) {
          w.Field("type", "custom_message");
          WriteCustomMessageFields(w, rec);
        } else if constexpr (std::is_same_v<R, ModelChangeRecord>) {
          w.Field("type", "model_change");
          w.Field("provider", rec.provider);
          w.Field("modelId", rec.model_id);
        } else if constexpr (std::is_same_v<R, ThinkingLevelChangeRecord>) {
          w.Field("type", "thinking_level_change");
          w.Field("thinkingLevel", rec.thinking_level);
        } else if constexpr (std::is_same_v<R, UsageRecord>) {
          w.Field("type", "usage");
          w.Field("usageKind", rec.kind);
          w.Key("usage");
          WriteUsage(w, rec.usage);
        } else if constexpr (std::is_same_v<R, CompactionBoundaryRecord>) {
          w.Field("type", "compaction");
          w.Field("summary", rec.summary);
          w.Field("firstKeptEntryId", rec.first_kept_record_id);
          w.Field("tokensBefore", rec.tokens_before);
          if (rec.usage.has_value()) {
            w.Key("usage");
            WriteUsage(w, *rec.usage);
          }
        } else if constexpr (std::is_same_v<R, BranchSummaryRecord>) {
          w.Field("type", "branch_summary");
          w.Field("summary", rec.summary);
          if (!rec.source_record_id.empty()) {
            w.Field("fromId", rec.source_record_id);
          }
          if (rec.usage.has_value()) {
            w.Key("usage");
            WriteUsage(w, *rec.usage);
          }
        } else if constexpr (std::is_same_v<R, LabelRecord>) {
          w.Field("type", "label");
          w.Field("targetId", rec.target_id);
          if (rec.label.has_value()) {
            w.Field("label", *rec.label);
          }
        } else {
          // Internal bookkeeping entries (branch_head, codemode_store,
          // session_info, context_handoff) are retained so tree search and
          // entry counts match the persisted session.
          w.Field("type", ConversationRecordKind(record));
        }
      },
      record);
}

[[nodiscard]] std::string SerializeSessionData(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view leaf_id, std::string_view base_cwd,
    const MediaBlobStore* media_blobs) {
  Writer w;
  w.BeginObject();
  w.Key("header");
  w.BeginObject();
  w.Field("type", "session");
  w.Field("version", header.version);
  w.Field("id", header.id);
  w.Field("timestamp", header.timestamp.empty()
                           ? detail::FormatIsoTimestampMs(detail::NowMs())
                           : header.timestamp);
  w.Field("cwd", header.cwd.empty() ? std::string{base_cwd} : header.cwd);
  if (!header.parent_session.empty()) {
    w.Field("parentSession", header.parent_session);
  }
  w.EndObject();

  w.BeginArray("entries");
  for (const StoredRecord& rec : records) {
    const std::string ts = rec.timestamp.empty()
                               ? detail::FormatIsoTimestampMs(rec.created_at_ms)
                               : rec.timestamp;
    w.BeginObject();
    w.Field("id", rec.id);
    w.Field("parentId", rec.parent_id);
    w.Field("timestamp", ts);
    WriteRecordPayload(w, rec.record, ts, media_blobs);
    w.EndObject();
  }
  w.EndArray();

  if (!leaf_id.empty()) {
    w.Field("leafId", leaf_id);
  } else {
    w.RawField("leafId", "null");
  }
  w.Field("systemPrompt", "");
  w.BeginArray("tools");
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

[[nodiscard]] std::string DefaultHtmlFilename(
    std::string_view source_session_path) {
  if (!source_session_path.empty() && source_session_path != ":memory:") {
    std::filesystem::path p{source_session_path};
    if (p.has_stem()) {
      return "pike-session-" + p.stem().string() + ".html";
    }
  }
  const std::string iso = detail::FormatIsoTimestampMs(detail::NowMs());
  std::string stamp = iso;
  for (char& c : stamp) {
    if (c == ':' || c == '.') c = '-';
  }
  return "session-" + stamp + ".html";
}

}  // namespace pike::session::html_export_detail

namespace pike::session::detail {

Result<std::string> ExportSnapshotToHtmlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view leaf_id, std::string_view default_cwd,
    std::string_view output_path, std::string_view source_session_path,
    const ExportSessionTheme& theme, const MediaBlobStore* media_blobs) {
  using namespace html_export_detail;
  if (records.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Nothing to export yet - start a conversation first");
  }
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : std::string{default_cwd};
  const std::string target_path =
      output_path.empty()
          ? NormalizePath(DefaultHtmlFilename(source_session_path), base_cwd)
          : NormalizePath(output_path, base_cwd);

  std::error_code ec;
  std::filesystem::create_directories(
      std::filesystem::path{target_path}.parent_path(), ec);

  const std::string json =
      SerializeSessionData(header, records, leaf_id, base_cwd, media_blobs);
  const std::string encoded = Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(json.data()), json.size()});

  std::string body_bg;
  std::string container_bg;
  std::string info_bg;
  const std::string theme_vars =
      BuildThemeVars(theme, &body_bg, &container_bg, &info_bg);

  PIKE_ASSIGN_OR_RETURN(
      std::string css,
      pike::ZlibDecompress(export_html_assets::kTemplateCssZlib));
  ReplaceAll(css, "{{THEME_VARS}}", theme_vars);
  ReplaceAll(css, "{{BODY_BG}}", body_bg);
  ReplaceAll(css, "{{CONTAINER_BG}}", container_bg);
  ReplaceAll(css, "{{INFO_BG}}", info_bg);

  PIKE_ASSIGN_OR_RETURN(
      std::string html,
      pike::ZlibDecompress(export_html_assets::kTemplateHtmlZlib));
  PIKE_ASSIGN_OR_RETURN(
      std::string marked_js,
      pike::ZlibDecompress(export_html_assets::kMarkedJsZlib));
  PIKE_ASSIGN_OR_RETURN(
      std::string marked_cjk_js,
      pike::ZlibDecompress(export_html_assets::kMarkedCjkFriendlyJsZlib));
  PIKE_ASSIGN_OR_RETURN(
      std::string highlight_js,
      pike::ZlibDecompress(export_html_assets::kHighlightJsZlib));
  PIKE_ASSIGN_OR_RETURN(
      std::string template_js,
      pike::ZlibDecompress(export_html_assets::kTemplateJsZlib));

  ReplaceAll(html, "{{CSS}}", css);
  ReplaceAll(html, "{{SESSION_DATA}}", encoded);
  ReplaceAll(html, "{{MARKED_JS}}", marked_js);
  ReplaceAll(html, "{{MARKED_CJK_FRIENDLY_JS}}", marked_cjk_js);
  ReplaceAll(html, "{{HIGHLIGHT_JS}}", highlight_js);
  ReplaceAll(html, "{{JS}}", template_js);

  PIKE_TRY(pike::WriteFileAtomically(
      target_path, html,
      {.mode = 0600, .fsync = false, .label = "HTML export file"}));
  return target_path;
}

}  // namespace pike::session::detail
