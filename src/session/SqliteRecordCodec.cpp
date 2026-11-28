#include "SqliteRecordCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/support/UniqueFd.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

template <>
struct glz::meta<pike::ai::ContentBlock> {
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr std::string_view tag = "type";
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto ids = std::array<std::string_view, 2>{"text", "image"};
};

template <>
struct glz::meta<pike::ai::AssistantBlock> {
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr std::string_view tag = "type";
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto ids =
      std::array<std::string_view, 3>{"text", "thinking", "tool_use"};
};

namespace pike::session {

namespace session_store_wire {

struct JsonlHeaderWire {
  std::string type{"pike_session_v1"};
  int version{1};
  std::string id{};
  std::string parent_session{};
  std::string agent_role{"root"};
  std::string worktree_path{};
  std::string cwd{};
  std::string name{};
  std::string active_cursor_id{};
  std::string timestamp{};
};

struct JsonlEntryEnvelopeWire {
  std::string type{"record"};
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::string kind{};
  std::string timestamp{};
  glz::raw_json payload{};
};

}  // namespace session_store_wire

namespace {

using namespace session_store_wire;
namespace fs = std::filesystem;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

std::string ExtractSessionIdOnly(std::string_view id_or_locator) {
  if (const auto split = SplitSessionLocator(id_or_locator);
      split.has_value()) {
    return split->second;
  }
  return std::string{id_or_locator};
}

template <typename W>
std::string WriteWireJson(const W& wire) {
  std::string out;
  (void)glz::write_json(wire, out);
  return out;
}

template <typename Alt>
Result<ConversationRecord> ParseRecordAlt(std::string_view json) {
  Alt val{};
  if (const auto ec = glz::read<kReadOpts>(val, json); ec) {
    return Fail(ErrorCode::kParseError, "Malformed session record JSON: " +
                                            glz::format_error(ec, json));
  }
  return ConversationRecord{std::move(val)};
}

template <std::size_t... Is>
std::string EncodeRecordByIndex(const ConversationRecord& record,
                                std::index_sequence<Is...>) {
  std::string out = "{}";
  const std::size_t idx = record.index();
  ((idx == Is ? (out = WriteWireJson(*std::get_if<Is>(&record)), 0) : 0), ...);
  return out;
}

template <std::size_t... Is>
Result<ConversationRecord> DecodeRecordByKind(std::string_view kind,
                                              std::string_view json,
                                              std::index_sequence<Is...>) {
  std::optional<Result<ConversationRecord>> matched;
  ((!matched.has_value() &&
            kind == std::variant_alternative_t<Is, ConversationRecord>::kKind
        ? (matched.emplace(
               ParseRecordAlt<
                   std::variant_alternative_t<Is, ConversationRecord>>(json)),
           0)
        : 0),
   ...);
  if (matched.has_value()) {
    return std::move(*matched);
  }
  return Fail(ErrorCode::kParseError,
              "Unknown session record kind '" + std::string{kind} + "'");
}

}  // namespace

std::string SerializeConversationRecordJson(const ConversationRecord& record) {
  return EncodeRecordByIndex(
      record,
      std::make_index_sequence<std::variant_size_v<ConversationRecord>>{});
}

Result<ConversationRecord> ParseConversationRecordJson(std::string_view kind,
                                                       std::string_view json) {
  return DecodeRecordByKind(
      kind, json,
      std::make_index_sequence<std::variant_size_v<ConversationRecord>>{});
}

namespace detail {

namespace {

void AppendAssistantBlockSearchableText(const pike::ai::AssistantBlock& block,
                                        std::string& out) {
  std::visit(
      [&out](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
          if (!item.text.empty()) {
            if (!out.empty()) {
              out += '\n';
            }
            out += item.text;
          }
        } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
          if (!out.empty()) {
            out += '\n';
          }
          out += item.name + " " + item.input_json;
        } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
          // Reasoning blocks are not FTS-indexed as user-facing transcript
          // text.
        } else {
          static_assert(false, "unhandled assistant block");
        }
      },
      block);
}

}  // namespace

std::string EncodeRecordPayloadJson(const ConversationRecord& record) {
  return SerializeConversationRecordJson(record);
}

Result<ConversationRecord> DecodeRecordPayloadJson(std::string_view kind,
                                                   std::string_view json) {
  return ParseConversationRecordJson(kind, json);
}

RecordMetrics ExtractRecordMetrics(const ConversationRecord& record) {
  RecordMetrics m;
  std::visit(
      [&m](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          m.searchable_text = rec.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          m.searchable_text = rec.text;
          for (const auto& tc : rec.tool_calls) {
            if (!m.searchable_text.empty()) {
              m.searchable_text += '\n';
            }
            m.searchable_text += tc.name + " " + tc.arguments;
          }
          if (m.searchable_text.empty() && !rec.blocks.empty()) {
            for (const pike::ai::AssistantBlock& blk : rec.blocks) {
              AppendAssistantBlockSearchableText(blk, m.searchable_text);
            }
          }
          if (rec.usage.has_value()) {
            m.input_tokens = rec.usage->input;
            m.output_tokens = rec.usage->output;
            m.cache_read_tokens = rec.usage->cache_read;
            m.cost_usd =
                rec.usage->cost.has_value() ? rec.usage->cost->total : 0.0;
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          m.searchable_text =
              rec.tool_name + "\n" + rec.content.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          m.searchable_text = rec.command + "\n" + rec.output.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord>) {
          m.searchable_text = rec.summary;
          if (rec.usage.has_value()) {
            m.input_tokens = rec.usage->input;
            m.output_tokens = rec.usage->output;
            m.cache_read_tokens = rec.usage->cache_read;
            m.cost_usd =
                rec.usage->cost.has_value() ? rec.usage->cost->total : 0.0;
          }
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          m.input_tokens = rec.usage.input;
          m.output_tokens = rec.usage.output;
          m.cache_read_tokens = rec.usage.cache_read;
          m.cost_usd = rec.usage.cost.has_value() ? rec.usage.cost->total : 0.0;
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          m.searchable_text = rec.name.value_or("");
        } else if constexpr (std::is_same_v<T, CheckpointRecord>) {
          m.searchable_text = rec.label + " " + rec.git_tree_sha;
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          m.searchable_text = rec.agent_role + "\n" + rec.task_summary + "\n" +
                              rec.result_summary;
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, LabelRecord>) {
          // Non-searchable metadata.
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
  return m;
}

bool IsCountedMessageKind(std::string_view kind) noexcept {
  return kind == "user" || kind == "assistant" || kind == "tool_result" ||
         kind == "bash_execution";
}

Result<std::string> ExtractFirstUserMessageTitle(
    std::string_view payload_json) {
  UserPromptRecord uw{};
  if (const auto ec = glz::read<kReadOpts>(uw, payload_json); ec) {
    return Fail(ErrorCode::kParseError, "Invalid user prompt JSON");
  }
  return SanitizeSessionName(uw.text);
}

std::string SerializeRecordJsonObject(std::string_view id,
                                      std::string_view parent_id,
                                      std::string_view timestamp,
                                      const ConversationRecord& record) {
  JsonlEntryEnvelopeWire env{
      .type = "record",
      .id = std::string{id},
      .parent_id = std::string{parent_id},
      .seq = 0,
      .kind = std::string{ConversationRecordKind(record)},
      .timestamp = std::string{timestamp},
      .payload = glz::raw_json{EncodeRecordPayloadJson(record)},
  };
  return WriteWireJson(env);
}

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view active_cursor_id, std::string_view default_cwd,
    std::string_view output_path) {
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : NormalizePath(default_cwd);
  const std::string sid = header.id.empty() ? "session" : header.id;
  const std::string target_path =
      output_path.empty()
          ? (fs::path{base_cwd} / ("pike-session-" + sid + ".jsonl")).string()
          : NormalizePath(output_path, base_cwd);

  std::error_code ec;
  const fs::path parent = fs::path{target_path}.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "Failed to create export directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }

  std::string body;
  JsonlHeaderWire hdr{
      .type = "pike_session_v1",
      .version = 1,
      .id = header.id,
      .parent_session = ExtractSessionIdOnly(header.parent_session),
      .agent_role =
          header.agent_role.empty() ? std::string{"root"} : header.agent_role,
      .worktree_path = header.worktree_path,
      .cwd = header.cwd.empty() ? base_cwd : header.cwd,
      .name = header.name,
      .active_cursor_id = std::string{active_cursor_id},
      .timestamp = header.timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                                            : header.timestamp,
  };
  body += WriteWireJson(hdr);
  body.push_back('\n');

  std::int64_t seq = 1;
  for (const StoredRecord& rec : records) {
    JsonlEntryEnvelopeWire env{
        .type = "record",
        .id = rec.id,
        .parent_id = rec.parent_id,
        .seq = rec.seq > 0 ? rec.seq : seq,
        .kind = std::string{ConversationRecordKind(rec.record)},
        .timestamp = rec.timestamp.empty()
                         ? FormatIsoTimestampMs(rec.created_at_ms)
                         : rec.timestamp,
        .payload = glz::raw_json{EncodeRecordPayloadJson(rec.record)},
    };
    ++seq;
    body += WriteWireJson(env);
    body.push_back('\n');
  }

  pike::UniqueFile f = pike::OpenFile(target_path.c_str(), "wb");
  if (f == nullptr) {
    return Fail(ErrorCode::kIoError,
                "Failed to open export file '" + target_path + "' for writing");
  }
  const std::size_t written = std::fwrite(body.data(), 1, body.size(), f.get());
  const int closed = pike::CloseFile(f);
  if (written != body.size() || closed != 0) {
    return Fail(ErrorCode::kIoError,
                "Failed to write export file '" + target_path + "'");
  }
  return target_path;
}

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  pike::UniqueFd fd{::open(resolved.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return Fail(ErrorCode::kNotFound,
                "Session JSONL file '" + resolved + "' does not exist");
  }
  std::string content;
  std::array<char, 4096> buf{};
  bool rd_err = false;
  for (;;) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      content.append(buf.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    rd_err = true;
    break;
  }
  (void)fd.Close();
  if (rd_err) {
    return Fail(ErrorCode::kIoError,
                "Failed to read session JSONL file '" + resolved + "'");
  }

  SessionSnapshot snap;
  bool saw_header = false;
  std::size_t pos = 0;
  std::int64_t next_seq = 1;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line =
        nl == std::string::npos
            ? std::string_view{content}.substr(pos)
            : std::string_view{content}.substr(pos, nl - pos);
    pos = nl == std::string::npos ? content.size() : nl + 1;
    while (!line.empty() &&
           (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;
    }

    if (!saw_header) {
      JsonlHeaderWire hdr{};
      if (const auto ec = glz::read<kReadOpts>(hdr, line);
          ec || hdr.type != "pike_session_v1") {
        return Fail(
            ErrorCode::kParseError,
            "Invalid pike_session_v1 JSONL header in '" + resolved + "'");
      }
      saw_header = true;
      const std::string role =
          hdr.agent_role.empty() ? std::string{"root"} : hdr.agent_role;
      snap.header = SessionHeader{
          .version = hdr.version,
          .id = hdr.id.empty() ? GenerateSessionId() : hdr.id,
          .timestamp = hdr.timestamp,
          .cwd = hdr.cwd.empty() ? std::string{fallback_cwd} : hdr.cwd,
          .parent_session = hdr.parent_session,
          .agent_role = role,
          .worktree_path = hdr.worktree_path,
          .name = hdr.name,
      };
      snap.summary.session_id = snap.header.id;
      snap.summary.cwd = snap.header.cwd;
      snap.summary.agent_role = role;
      snap.summary.worktree_path = hdr.worktree_path;
      snap.summary.name = hdr.name;
      snap.summary.active_record_id = hdr.active_cursor_id;
      snap.summary.created_ms =
          ParseIsoTimestampMs(hdr.timestamp).value_or(NowMs());
      snap.summary.updated_ms = snap.summary.created_ms;
      continue;
    }

    JsonlEntryEnvelopeWire env{};
    if (const auto ec = glz::read<kReadOpts>(env, line);
        ec || env.type != "record") {
      return Fail(ErrorCode::kParseError,
                  "Invalid pike_session_v1 record line in '" + resolved + "'");
    }
    PIKE_ASSIGN_OR_RETURN(ConversationRecord decoded,
                          DecodeRecordPayloadJson(env.kind, env.payload.str));
    const std::int64_t ms =
        ParseIsoTimestampMs(env.timestamp).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);
    if (snap.summary.first_message.empty()) {
      if (const auto* u = std::get_if<UserPromptRecord>(&decoded)) {
        snap.summary.first_message = SanitizeSessionName(u->text);
      }
    }
    if (const auto* info = std::get_if<SessionInfoRecord>(&decoded)) {
      snap.summary.name = SanitizeSessionName(info->name.value_or(""));
      snap.header.name = snap.summary.name;
    }
    if (IsCountedMessageKind(env.kind)) {
      ++snap.summary.message_count;
    }
    const std::int64_t effective_seq = env.seq >= next_seq ? env.seq : next_seq;
    snap.records.push_back(StoredRecord{
        .id = env.id.empty() ? GenerateShortHexId() : env.id,
        .parent_id = env.parent_id,
        .seq = effective_seq,
        .timestamp = env.timestamp,
        .created_at_ms = ms,
        .record = std::move(decoded),
    });
    next_seq = effective_seq + 1;
  }

  if (!saw_header) {
    return Fail(ErrorCode::kParseError,
                "Empty session JSONL file '" + resolved + "'");
  }
  snap.summary.record_count = snap.records.size();
  snap.summary.title = !snap.summary.name.empty() ? snap.summary.name
                                                  : snap.summary.first_message;
  if (snap.summary.active_record_id.empty() && !snap.records.empty()) {
    snap.summary.active_record_id = snap.records.back().id;
  }
  return snap;
}

}  // namespace detail
}  // namespace pike::session
