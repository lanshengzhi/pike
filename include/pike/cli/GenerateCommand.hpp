#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike {
class OffloadPool;
}

namespace pike::cli {

// Optional native JSON Schema wire constraint for `daemon_generate_text` and
// `pike generate --json`. Accepts either `json_schema` (object or stringified
// JSON object) or alias `schema`. When present, success additionally requires
// normal completion and `text` containing exactly one complete JSON value (any
// JSON type) surrounded only by RFC 8259 JSON whitespace; Pike checks syntax
// only and places the parsed value in `GenerateTextResponse::json` (an explicit
// JSON `null` stays present as `"null"`), leaving full schema conformance to
// the caller. Fences, prose, multiple values, malformed or truncated text, and
// length/refusal/filter/tool-only/empty finishes fail without another
// inference.
struct GenerateOutputSchemaWire {
  std::string name{};
  std::optional<pike::json::RawJson> json_schema{};
  std::optional<pike::json::RawJson> schema{};
  bool strict{true};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateOutputSchemaWire;
    return std::tuple{
        Field("name", &T::name, {.omit_empty = true}),
        Field("json_schema", &T::json_schema),
        Field("schema", &T::schema),
        Field("strict", &T::strict),
    };
  }

  bool operator==(const GenerateOutputSchemaWire&) const = default;
};

// Ephemeral read-only codebase investigation options for `daemon_generate_text`
// and `pike generate --json`.
struct GenerateInvestigateOptions {
  std::string cwd{};
  std::vector<std::string> extra_read_roots{};
  std::optional<std::uint32_t> max_turns{};
  std::optional<std::uint64_t> timeout_ms{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateInvestigateOptions;
    return std::tuple{
        Field("cwd", &T::cwd, {.required = true, .non_empty = true}),
        Field("extra_read_roots", &T::extra_read_roots, {.omit_empty = true}),
        Field("max_turns", &T::max_turns),
        Field("timeout_ms", &T::timeout_ms),
    };
  }

  bool operator==(const GenerateInvestigateOptions&) const = default;
};

// Wire request shared across `daemon_generate_text` and `pike generate --json`.
struct GenerateTextRequest {
  std::optional<std::string> model{};
  std::optional<std::string> thinking{};
  std::optional<std::string> system_prompt{};
  std::string prompt{};
  std::vector<pike::AttachmentInput> attachments{};
  std::optional<GenerateOutputSchemaWire> output_schema{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<double> temperature{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<GenerateInvestigateOptions> investigate{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateTextRequest;
    return std::tuple{
        Field("model", &T::model),
        Field("thinking", &T::thinking),
        Field("system_prompt", &T::system_prompt),
        Field("prompt", &T::prompt),
        Field("attachments", &T::attachments, {.omit_empty = true}),
        Field("output_schema", &T::output_schema),
        Field("max_tokens", &T::max_tokens),
        Field("temperature", &T::temperature),
        Field("timeout_ms", &T::timeout_ms),
        Field("investigate", &T::investigate),
    };
  }

  bool operator==(const GenerateTextRequest&) const = default;
};

struct GenerateUsageWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::int64_t cache_read{0};
  std::int64_t cache_write{0};
  std::int64_t total_tokens{0};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateUsageWire;
    return std::tuple{
        Field("input", &T::input),
        Field("output", &T::output),
        Field("cache_read", &T::cache_read),
        Field("cache_write", &T::cache_write),
        Field("total_tokens", &T::total_tokens),
    };
  }

  bool operator==(const GenerateUsageWire&) const = default;
};

struct GenerateTextResponse {
  std::string text{};
  std::optional<pike::json::RawJson> json{};
  std::string provider{};
  std::string model{};
  std::optional<std::string> response_model{};
  std::optional<GenerateUsageWire> usage{};
  std::vector<std::string> warnings{};
  // Present when generation ends at the model's output limit.
  std::optional<std::string> outcome{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateTextResponse;
    return std::tuple{
        Field("text", &T::text),
        Field("json", &T::json),
        Field("provider", &T::provider, {.omit_empty = true}),
        Field("model", &T::model, {.omit_empty = true}),
        Field("response_model", &T::response_model),
        Field("usage", &T::usage),
        Field("warnings", &T::warnings, {.omit_empty = true}),
        Field("outcome", &T::outcome),
    };
  }

  bool operator==(const GenerateTextResponse&) const = default;
};

// Redacted error payload emitted by `daemon_generate_text` and
// `pike generate --json`.
struct GenerateErrorWire {
  std::string code{};
  std::optional<std::int64_t> http_status{};
  std::string message{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GenerateErrorWire;
    return std::tuple{
        Field("code", &T::code),
        Field("http_status", &T::http_status),
        Field("message", &T::message),
    };
  }

  bool operator==(const GenerateErrorWire&) const = default;
};

// Runtime wiring options for `RunGenerateTextCoroutine`.
struct GenerateRuntimeOptions {
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  bool offline{false};
  bool allow_env_mock{true};
  // Optional warm shared runtime (e.g., owned by Resident Daemon or test
  // fixture). When non-null, single-shot requests execute directly on this
  // runtime without re-opening config or allocating a session.
  pike::ai::ModelRuntime* shared_runtime{nullptr};
  // Optional shared HttpClient on `loop` for opening a runtime or running
  // ephemeral `investigate` mode.
  pike::HttpClient* shared_http_client{nullptr};
  // A daemon shares its file workers across concurrent Generate requests.
  pike::OffloadPool* shared_offload_pool{nullptr};
};

// Converts an internal `pike::Error` into a redacted `{ code, http_status?,
// message }` wire payload without raw upstream bodies or secrets.
[[nodiscard]] GenerateErrorWire MakeGenerateErrorWire(const pike::Error& err);

// Executes a direct single-shot `ModelRuntime::Inference().Stream(...)` text
// generation request (zero session allocation, zero JSONL persistence, zero
// `.pike/` reads) or, when `request.investigate` is present, an ephemeral
// read-only `InMemory` `SessionChannel` investigation.
[[nodiscard]] pike::Task<pike::Result<GenerateTextResponse>>
RunGenerateTextCoroutine(pike::EventLoop& loop, GenerateTextRequest request,
                         GenerateRuntimeOptions options = {},
                         pike::CancelToken token = {});

[[nodiscard]] std::string FormatGenerateHelp();

// Standalone CLI entry point for
// `pike generate [--json] [--prompt <text>] [--model <m>] [--system-prompt
// <s>]`.
int RunGenerateCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
