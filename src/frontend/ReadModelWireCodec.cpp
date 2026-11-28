#include "pike/frontend/ReadModelWireCodec.hpp"

#include "pike/session/ConversationRecord.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace pike::frontend::codec_wire {

struct ConversationRecordEnvelopeWire {
  std::string record_kind{};
  glz::raw_json record{};
};

struct ReadModelEventWire {
  std::string type{};  // "read_model_base" | "read_model_patch"
  std::uint64_t revision{0};
  std::string patch_kind{};
  glz::raw_json payload{};
};

}  // namespace pike::frontend::codec_wire

template <>
struct glz::from<glz::JSON, pike::session::ConversationRecord> {
  template <auto Opts>
  static void op(pike::session::ConversationRecord& value,
                 glz::is_context auto&& ctx, auto&& it, auto end) {
    pike::frontend::codec_wire::ConversationRecordEnvelopeWire env{};
    glz::parse<glz::JSON>::op<Opts>(env, ctx, it, end);
    if (bool(ctx.error)) {
      return;
    }
    auto parsed = pike::session::ParseConversationRecordJson(env.record_kind,
                                                             env.record.str);
    if (!parsed.has_value()) {
      ctx.error = glz::error_code::syntax_error;
      return;
    }
    value = std::move(*parsed);
  }
};

template <>
struct glz::to<glz::JSON, pike::session::ConversationRecord> {
  template <auto Opts>
  static void op(const pike::session::ConversationRecord& value,
                 glz::is_context auto&& ctx, auto&& b, auto& ix) {
    const pike::frontend::codec_wire::ConversationRecordEnvelopeWire env{
        .record_kind =
            std::string{pike::session::ConversationRecordKind(value)},
        .record = glz::raw_json{pike::session::SerializeConversationRecordJson(
            value)},
    };
    glz::serialize<glz::JSON>::op<Opts>(env, ctx, b, ix);
  }
};

namespace pike::frontend {

namespace {

using namespace codec_wire;
constexpr glz::opts kLenient{.error_on_unknown_keys = false};

template <typename Variant, std::size_t... Is>
void EncodeVariantImpl(const Variant& value, std::string& kind_out,
                       std::string& payload_out, std::index_sequence<Is...>) {
  payload_out = "{}";
  const std::size_t idx = value.index();
  ((idx == Is
        ? (kind_out =
               std::string{std::variant_alternative_t<Is, Variant>::kKind},
           payload_out =
               glz::write_json(*std::get_if<Is>(&value)).value_or("{}"),
           0)
        : 0),
   ...);
}

template <typename Variant>
void EncodeVariantByKind(const Variant& value, std::string& kind_out,
                         std::string& payload_out) {
  EncodeVariantImpl(value, kind_out, payload_out,
                    std::make_index_sequence<std::variant_size_v<Variant>>{});
}

template <typename Variant, typename Alt>
pike::Result<Variant> ParseVariantAlt(std::string_view raw) {
  Alt val{};
  if constexpr (glz::reflect<Alt>::size == 0) {
    if (raw.empty() || raw == "{}") {
      return Variant{std::move(val)};
    }
  }
  if (const auto ec = glz::read<kLenient>(val, raw); ec) {
    return pike::Fail(pike::ErrorCode::kParseError, glz::format_error(ec, raw));
  }
  return Variant{std::move(val)};
}

template <typename Variant, std::size_t... Is>
pike::Result<Variant> DecodeVariantImpl(std::string_view kind,
                                        std::string_view raw,
                                        std::string_view type_label,
                                        std::index_sequence<Is...>) {
  std::optional<pike::Result<Variant>> matched;
  ((!matched.has_value() &&
            kind == std::variant_alternative_t<Is, Variant>::kKind
        ? (matched.emplace(
               ParseVariantAlt<Variant,
                               std::variant_alternative_t<Is, Variant>>(raw)),
           0)
        : 0),
   ...);
  if (matched.has_value()) {
    return std::move(*matched);
  }
  return pike::Fail(pike::ErrorCode::kParseError,
                    "unknown " + std::string{type_label} + " kind '" +
                        std::string{kind} + "'");
}

template <typename Variant>
pike::Result<Variant> DecodeVariantByKind(std::string_view kind,
                                          std::string_view raw,
                                          std::string_view type_label) {
  return DecodeVariantImpl<Variant>(
      kind, raw, type_label,
      std::make_index_sequence<std::variant_size_v<Variant>>{});
}

}  // namespace

std::string SerializeReadModelEventJson(
    const pike::session::ReadModelEvent& event) {
  ReadModelEventWire wire;
  std::visit(
      [&wire](const auto& ev) {
        using T = std::decay_t<decltype(ev)>;
        if constexpr (std::is_same_v<T, pike::session::ReadModelBase>) {
          wire.type = "read_model_base";
          wire.revision = ev.revision;
          wire.payload.str = glz::write_json(ev).value_or("{}");
        } else if constexpr (std::is_same_v<T, pike::session::ReadModelPatch>) {
          wire.type = "read_model_patch";
          wire.revision = ev.revision;
          EncodeVariantByKind(ev.payload, wire.patch_kind, wire.payload.str);
        } else {
          static_assert(false, "unhandled read model event");
        }
      },
      event);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<pike::session::ReadModelEvent> ParseReadModelEventJson(
    std::string_view json) {
  ReadModelEventWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.type == "read_model_base") {
    pike::session::ReadModelBase base{};
    if (const auto ec = glz::read<kLenient>(base, wire.payload.str); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, wire.payload.str));
    }
    return pike::session::ReadModelEvent{std::move(base)};
  }
  if (wire.type == "read_model_patch") {
    PIKE_ASSIGN_OR_RETURN(
        pike::session::ReadModelPatchPayload payload,
        DecodeVariantByKind<pike::session::ReadModelPatchPayload>(
            wire.patch_kind, wire.payload.str, "read model patch"));
    return pike::session::ReadModelEvent{pike::session::ReadModelPatch{
        .revision = wire.revision,
        .payload = std::move(payload),
    }};
  }
  return pike::Fail(pike::ErrorCode::kParseError,
                    "unknown read model event type '" + wire.type + "'");
}

}  // namespace pike::frontend
