#include "pike/session/ConversationRecord.hpp"

#include <glaze/glaze.hpp>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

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
namespace {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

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

}  // namespace pike::session
