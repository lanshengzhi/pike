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
#include <vector>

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

struct SessionCommandWire {
  std::string kind{};
  glz::raw_json payload{};
};

struct DaemonClientWire {
  std::string pike_channel{};  // "attach" | "command" | "refresh_models" |
                               // "reload_providers" | "detach"
  std::uint64_t req_id{0};
  bool refresh_catalog{false};
  std::optional<pike::session::SessionOpenSpec> spec{};
  glz::raw_json command{};
};

struct DaemonServerWire {
  std::string pike_channel{};  // "attached" | "ack" | "event" |
                               // "models_refreshed" | "providers_reloaded"
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  glz::raw_json snapshot_event{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
  std::vector<std::string> active_tools{};
  std::optional<std::vector<std::string>> updated_active_tools{};
  glz::raw_json event{};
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

std::string SerializeSessionCommandJson(
    const pike::session::SessionCommand& command) {
  SessionCommandWire wire;
  EncodeVariantByKind(command, wire.kind, wire.payload.str);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<pike::session::SessionCommand> ParseSessionCommandJson(
    std::string_view json) {
  SessionCommandWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  return DecodeVariantByKind<pike::session::SessionCommand>(
      wire.kind, wire.payload.str, "session command");
}

std::string SerializeDaemonClientFrame(const DaemonClientFrame& frame) {
  DaemonClientWire wire;
  wire.command.str = "null";
  std::visit(
      [&wire](const auto& f) {
        using T = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<T, DaemonClientAttach>) {
          wire.pike_channel = "attach";
          wire.spec = f.spec;
        } else if constexpr (std::is_same_v<T, DaemonClientCommand>) {
          wire.pike_channel = "command";
          wire.req_id = f.req_id;
          wire.command.str = SerializeSessionCommandJson(f.command);
        } else if constexpr (std::is_same_v<T, DaemonClientRefreshModels>) {
          wire.pike_channel = "refresh_models";
          wire.req_id = f.req_id;
        } else if constexpr (std::is_same_v<T, DaemonClientReloadProviders>) {
          wire.pike_channel = "reload_providers";
          wire.req_id = f.req_id;
          wire.refresh_catalog = f.refresh_catalog;
        } else if constexpr (std::is_same_v<T, DaemonClientDetach>) {
          wire.pike_channel = "detach";
        } else {
          static_assert(false, "unhandled daemon client frame");
        }
      },
      frame);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<DaemonClientFrame> ParseDaemonClientFrame(std::string_view json) {
  DaemonClientWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.pike_channel == "attach") {
    return DaemonClientFrame{DaemonClientAttach{
        .spec = wire.spec.value_or(pike::session::SessionOpenSpec{}),
    }};
  }
  if (wire.pike_channel == "command") {
    PIKE_ASSIGN_OR_RETURN(pike::session::SessionCommand cmd,
                          ParseSessionCommandJson(wire.command.str));
    return DaemonClientFrame{DaemonClientCommand{
        .req_id = wire.req_id,
        .command = std::move(cmd),
    }};
  }
  if (wire.pike_channel == "refresh_models") {
    return DaemonClientFrame{DaemonClientRefreshModels{.req_id = wire.req_id}};
  }
  if (wire.pike_channel == "reload_providers") {
    return DaemonClientFrame{DaemonClientReloadProviders{
        .req_id = wire.req_id,
        .refresh_catalog = wire.refresh_catalog,
    }};
  }
  if (wire.pike_channel == "detach") {
    return DaemonClientFrame{DaemonClientDetach{}};
  }
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown pike_channel client frame '" + wire.pike_channel + "'");
}

std::string SerializeDaemonServerFrame(const DaemonServerFrame& frame) {
  DaemonServerWire wire;
  wire.snapshot_event.str = "null";
  wire.event.str = "null";
  std::visit(
      [&wire](const auto& f) {
        using T = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<T, DaemonServerAttached>) {
          wire.pike_channel = "attached";
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
          if (f.ok) {
            wire.snapshot_event.str = SerializeReadModelEventJson(
                pike::session::ReadModelEvent{f.snapshot});
            wire.available_models = f.available_models;
            wire.provider_statuses = f.provider_statuses;
            wire.active_tools = f.active_tools;
          }
        } else if constexpr (std::is_same_v<T, DaemonServerAck>) {
          wire.pike_channel = "ack";
          wire.req_id = f.req_id;
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
          wire.updated_active_tools = f.active_tools;
        } else if constexpr (std::is_same_v<T, DaemonServerEvent>) {
          wire.pike_channel = "event";
          wire.event.str = SerializeReadModelEventJson(f.event);
          wire.updated_active_tools = f.active_tools;
        } else if constexpr (std::is_same_v<T, DaemonServerModelsRefreshed>) {
          wire.pike_channel = "models_refreshed";
          wire.req_id = f.req_id;
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
          if (f.ok) {
            wire.available_models = f.available_models;
          }
        } else if constexpr (std::is_same_v<T, DaemonServerProvidersReloaded>) {
          wire.pike_channel = "providers_reloaded";
          wire.req_id = f.req_id;
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
          if (f.ok) {
            wire.available_models = f.available_models;
            wire.provider_statuses = f.provider_statuses;
          }
        } else {
          static_assert(false, "unhandled daemon server frame");
        }
      },
      frame);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<DaemonServerFrame> ParseDaemonServerFrame(std::string_view json) {
  DaemonServerWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.pike_channel == "attached") {
    DaemonServerAttached out{
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
        .available_models = std::move(wire.available_models),
        .active_tools = std::move(wire.active_tools),
        .provider_statuses = std::move(wire.provider_statuses),
    };
    if (out.ok && !wire.snapshot_event.str.empty() &&
        wire.snapshot_event.str != "null") {
      PIKE_ASSIGN_OR_RETURN(pike::session::ReadModelEvent ev,
                            ParseReadModelEventJson(wire.snapshot_event.str));
      if (auto* b = std::get_if<pike::session::ReadModelBase>(&ev)) {
        out.snapshot = std::move(*b);
      }
    }
    return DaemonServerFrame{std::move(out)};
  }
  if (wire.pike_channel == "ack") {
    return DaemonServerFrame{DaemonServerAck{
        .req_id = wire.req_id,
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
        .active_tools = std::move(wire.updated_active_tools),
    }};
  }
  if (wire.pike_channel == "event") {
    PIKE_ASSIGN_OR_RETURN(pike::session::ReadModelEvent ev,
                          ParseReadModelEventJson(wire.event.str));
    return DaemonServerFrame{DaemonServerEvent{
        .event = std::move(ev),
        .active_tools = std::move(wire.updated_active_tools),
    }};
  }
  if (wire.pike_channel == "models_refreshed") {
    return DaemonServerFrame{DaemonServerModelsRefreshed{
        .req_id = wire.req_id,
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
        .available_models = std::move(wire.available_models),
    }};
  }
  if (wire.pike_channel == "providers_reloaded") {
    return DaemonServerFrame{DaemonServerProvidersReloaded{
        .req_id = wire.req_id,
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
        .available_models = std::move(wire.available_models),
        .provider_statuses = std::move(wire.provider_statuses),
    }};
  }
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown pike_channel server frame '" + wire.pike_channel + "'");
}

bool IsNativeChannelFirstLine(std::string_view json) {
  glz::generic doc{};
  if (glz::read<kLenient>(doc, json)) {
    return false;
  }
  return doc.is_object() && doc.contains("pike_channel");
}

}  // namespace pike::frontend
