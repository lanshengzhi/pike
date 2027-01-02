#include "pike/cli/GenerateCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace generate_detail {

constexpr std::uint32_t kDefaultInvestigateMaxTurns = 12U;
constexpr std::uint32_t kMaxInvestigateMaxTurns = 64U;
constexpr std::uint64_t kDefaultInvestigateTimeoutMs = 120'000U;
constexpr std::size_t kMaxRedactedErrorChars = 256U;

using pike::cli::ErrorCodeSnakeName;

std::string RedactErrorMessage(const pike::Error& err) {
  std::string msg = err.message;
  // Truncate multiline dumps or raw upstream response bodies.
  if (const std::size_t nl = msg.find_first_of("\r\n");
      nl != std::string::npos) {
    msg.resize(nl);
  }
  const std::string lower = pike::ToLowerAscii(msg);
  for (std::string_view marker :
       {std::string_view{"{\"error\""}, std::string_view{"<!doctype"},
        std::string_view{"<html"}, std::string_view{"body: {"},
        std::string_view{"response body:"}}) {
    if (const std::size_t pos = lower.find(marker); pos != std::string::npos) {
      msg.resize(pos);
      break;
    }
  }
  // Redact obvious credential prefixes if echoed in a gateway message.
  for (std::string_view prefix :
       {std::string_view{"sk-"}, std::string_view{"Bearer "},
        std::string_view{"AIza"}}) {
    std::size_t pos = 0;
    while ((pos = msg.find(prefix, pos)) != std::string::npos) {
      std::size_t end = pos + prefix.size();
      while (end < msg.size() && msg[end] != ' ' && msg[end] != '"' &&
             msg[end] != '\'' && msg[end] != ',' && msg[end] != ')') {
        ++end;
      }
      msg.replace(pos, end - pos, "[redacted]");
      pos += 10U;
    }
  }
  msg = std::string{pike::TrimAscii(msg)};
  while (!msg.empty() && (msg.back() == ':' || msg.back() == '-')) {
    msg.pop_back();
    msg = std::string{pike::TrimAscii(msg)};
  }
  if (msg.size() > kMaxRedactedErrorChars) {
    msg.resize(kMaxRedactedErrorChars);
    msg += "...";
  }
  if (msg.empty()) {
    if (err.sys_or_http_code >= 100 && err.sys_or_http_code < 600) {
      return "Upstream request failed (HTTP " +
             std::to_string(err.sys_or_http_code) + ")";
    }
    return std::string{ErrorCodeSnakeName(err.code)};
  }
  return msg;
}

std::string BasenameOf(std::string_view path) {
  while (!path.empty() && path.back() == '/') {
    path.remove_suffix(1U);
  }
  const std::size_t slash = path.find_last_of('/');
  return slash == std::string_view::npos ? std::string{path}
                                         : std::string{path.substr(slash + 1U)};
}

std::string_view StripDataUrlPrefix(std::string_view raw) noexcept {
  if (!raw.starts_with("data:")) {
    return raw;
  }
  const std::size_t marker = raw.find(";base64,");
  if (marker == std::string_view::npos) {
    return raw;
  }
  return raw.substr(marker + 8U);
}

pike::Result<pike::ai::OutputSchema> ResolveOutputSchema(
    const GenerateOutputSchemaWire& wire) {
  const pike::json::RawJson* src = nullptr;
  if (wire.json_schema.has_value() && !wire.json_schema->str.empty()) {
    src = &*wire.json_schema;
  } else if (wire.schema.has_value() && !wire.schema->str.empty()) {
    src = &*wire.schema;
  }
  if (src == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "output_schema requires non-empty 'json_schema'");
  }
  PIKE_ASSIGN_OR_RETURN(const auto doc, pike::json::ParseDoc(src->str));
  std::string schema_json;
  if (doc.Root().IsObject()) {
    schema_json = doc.Root().AsRawJson();
  } else if (const auto s = doc.Root().AsString()) {
    PIKE_ASSIGN_OR_RETURN(const auto inner, pike::json::ParseDoc(*s));
    if (!inner.Root().IsObject()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "output_schema.json_schema must be a JSON object");
    }
    schema_json = inner.Root().AsRawJson();
  } else {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "output_schema.json_schema must be a JSON object");
  }
  return pike::ai::OutputSchema{
      .name = wire.name.empty() ? std::string{"response"} : wire.name,
      .json_schema = std::move(schema_json),
      .strict = wire.strict,
  };
}

struct LoadedAttachment {
  pike::MediaRef ref{};
  std::string data_base64{};
  bool is_pdf{false};
  bool omitted_for_budget{false};
  std::string omit_reason{};
};

struct LoadedAttachments {
  std::vector<LoadedAttachment> items{};
  std::vector<std::string> warnings{};
};

pike::Result<LoadedAttachments> LoadAndValidateAttachments(
    std::span<const pike::AttachmentInput> inputs, pike::CancelToken token) {
  if (inputs.size() > pike::kMaxAttachmentsPerTurn) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "too many attachments (maximum " +
                          std::to_string(pike::kMaxAttachmentsPerTurn) +
                          " per request)");
  }

  LoadedAttachments out{};
  std::unordered_set<std::string> seen_sha256;
  std::size_t total_image_bytes = 0U;
  std::size_t active_base64_bytes = 0U;
  std::uint32_t active_pdf_pages = 0U;

  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (token.IsCancelled())
      return pike::Fail(pike::ErrorCode::kCancelled, "generate_text cancelled");
    const auto& att = inputs[i];
    const bool has_path = att.path.has_value() && !att.path->empty();
    const bool has_data = att.data.has_value() && !att.data->empty();
    if (!has_path && !has_data) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "attachment[" + std::to_string(i) +
                            "] requires non-empty 'path' or 'data'");
    }
    if (has_path && has_data) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "attachment[" + std::to_string(i) +
                            "] cannot specify both 'path' and 'data'");
    }

    std::string raw_bytes;
    std::string filename = att.filename.value_or("");
    if (has_path) {
      const std::string resolved_path = pike::config::ExpandTilde(*att.path);
      PIKE_ASSIGN_OR_RETURN(
          raw_bytes, pike::ReadMediaFileBounded(resolved_path,
                                                pike::kMaxPdfAttachmentBytes));
      if (filename.empty()) {
        filename = BasenameOf(resolved_path);
      }
    } else {
      PIKE_ASSIGN_OR_RETURN(raw_bytes,
                            pike::Base64Decode(StripDataUrlPrefix(*att.data)));
      if (filename.empty()) {
        filename = "attachment-" + std::to_string(i + 1U);
      }
    }

    if (token.IsCancelled())
      return pike::Fail(pike::ErrorCode::kCancelled, "generate_text cancelled");
    const std::span<const std::uint8_t> byte_span{
        reinterpret_cast<const std::uint8_t*>(raw_bytes.data()),
        raw_bytes.size()};
    PIKE_ASSIGN_OR_RETURN(const pike::ValidatedMedia validated,
                          pike::ValidateMediaBytes(byte_span));

    if (!seen_sha256.insert(validated.sha256).second) {
      continue;  // Per-request SHA-256 deduplication.
    }

    const bool is_pdf = (validated.mime_type == "application/pdf");
    if (!is_pdf) {
      if (total_image_bytes + raw_bytes.size() >
          pike::kMaxTotalImageBytesPerTurn) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "total image attachments exceed 80 MiB per-request limit");
      }
      total_image_bytes += raw_bytes.size();
    }

    const std::size_t b64_len = ((raw_bytes.size() + 2U) / 3U) * 4U;
    LoadedAttachment loaded{
        .ref =
            pike::MediaRef{
                .sha256 = validated.sha256,
                .mime_type = validated.mime_type,
                .byte_size = validated.byte_size,
                .filename = std::move(filename),
                .page_count = validated.page_count,
            },
        .is_pdf = is_pdf,
    };

    if (is_pdf) {
      if (!validated.page_count.has_value()) {
        loaded.omitted_for_budget = true;
        loaded.omit_reason = "unparseable PDF page count";
        out.warnings.push_back("PDF attachment '" + loaded.ref.filename +
                               "' downgraded to text reference (" +
                               loaded.omit_reason + ")");
      } else if (active_pdf_pages + *validated.page_count >
                 pike::kMaxActivePdfPages) {
        loaded.omitted_for_budget = true;
        loaded.omit_reason = "exceeds 100-page active PDF budget";
        out.warnings.push_back("PDF attachment '" + loaded.ref.filename +
                               "' downgraded to text reference (" +
                               loaded.omit_reason + ")");
      } else if (active_base64_bytes + b64_len > pike::kMaxActiveBase64Bytes) {
        loaded.omitted_for_budget = true;
        loaded.omit_reason = "exceeds 24 MiB active base64 budget";
        out.warnings.push_back("PDF attachment '" + loaded.ref.filename +
                               "' downgraded to text reference (" +
                               loaded.omit_reason + ")");
      } else {
        active_pdf_pages += *validated.page_count;
        active_base64_bytes += b64_len;
        loaded.data_base64 = pike::Base64Encode(byte_span);
      }
    } else {
      if (active_base64_bytes + b64_len > pike::kMaxActiveBase64Bytes) {
        loaded.omitted_for_budget = true;
        loaded.omit_reason = "exceeds 24 MiB active base64 budget";
        out.warnings.push_back("Image attachment '" + loaded.ref.filename +
                               "' downgraded to text reference (" +
                               loaded.omit_reason + ")");
      } else {
        active_base64_bytes += b64_len;
        loaded.data_base64 = pike::Base64Encode(byte_span);
      }
    }

    out.items.push_back(std::move(loaded));
  }
  return out;
}

// Strict structured Generate result syntax (L1 §3, final reconciliation Q57):
// exactly one complete JSON value of any JSON type, surrounded only by RFC 8259
// JSON whitespace (space, HTAB, LF, CR). ParseDoc skips only those four bytes
// and rejects trailing content; do not TrimAscii here because TrimAscii also
// strips non-JSON \f and \v. Full schema conformance belongs to the caller.
pike::Result<std::string> ParseSingleJsonValue(std::string_view raw) {
  const auto doc = pike::json::ParseDoc(raw);
  if (!doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kParseError,
        "Model response for output_schema must be exactly one complete JSON "
        "value surrounded only by JSON whitespace");
  }
  return doc->Root().AsRawJson();
}

bool IsHttp400OrBadRequest(const pike::Error& err) noexcept {
  return err.sys_or_http_code == 400 ||
         (err.sys_or_http_code == 0 &&
          err.code == pike::ErrorCode::kUpstreamBadRequest);
}

bool LooksLikeMediaRejection(const pike::Error& err) {
  const std::string lower = pike::ToLowerAscii(err.message);
  constexpr std::array<std::string_view, 12> kMediaHints = {
      "image",      "vision",      "pdf",        "document",
      "input_file", "file_data",   "image_url",  "multimodal",
      "media_type", "inline_data", "inlinedata", "unsupported content"};
  return std::ranges::any_of(kMediaHints, [&](std::string_view hint) {
    return lower.find(hint) != std::string::npos;
  });
}

bool LooksLikeSchemaRejection(const pike::Error& err) {
  const std::string lower = pike::ToLowerAscii(err.message);
  constexpr std::array<std::string_view, 10> kSchemaHints = {
      "response_format",    "json_schema",      "output_config",
      "responsejsonschema", "responsemimetype", "text.format",
      "structured output",  "schema",           "unsupported parameter",
      "unknown field"};
  return std::ranges::any_of(kSchemaHints, [&](std::string_view hint) {
    return lower.find(hint) != std::string::npos;
  });
}

std::string BuildPromptEnforcedSchemaInstruction(
    const pike::ai::OutputSchema& schema) {
  return pike::StrCat(
      {"Respond ONLY with valid JSON strictly conforming to the following JSON "
       "Schema (no markdown prose or commentary outside the JSON):\n",
       schema.json_schema});
}

GenerateUsageWire ConvertUsage(const pike::ai::TokenUsage& u) noexcept {
  return GenerateUsageWire{
      .input = u.input,
      .output = u.output,
      .cache_read = u.cache_read,
      .cache_write = u.cache_write,
      .total_tokens = u.total_tokens,
  };
}

void AccumulateUsage(std::optional<GenerateUsageWire>& dst,
                     const pike::ai::TokenUsage& turn) noexcept {
  if (!dst.has_value()) {
    dst = ConvertUsage(turn);
    return;
  }
  dst->input += turn.input;
  dst->output += turn.output;
  dst->cache_read += turn.cache_read;
  dst->cache_write += turn.cache_write;
  dst->total_tokens += turn.total_tokens;
}

struct ResolvedModelTarget {
  std::string provider{};
  std::string model_key{};
  std::optional<pike::ai::ModelInfo> info{};
};

pike::Task<pike::Result<ResolvedModelTarget>> ResolveModelTarget(
    pike::ai::ModelRuntime& rt, const std::optional<std::string>& requested_opt,
    pike::CancelToken token) {
  const std::string requested{
      pike::TrimAscii(requested_opt.value_or(std::string{}))};
  const bool use_default =
      requested.empty() || pike::EqualsIgnoreCaseAscii(requested, "default");

  if (use_default) {
    std::string def = rt.Catalog().DefaultModel();
    if (def.empty() && !rt.Inference().IsMock() && !rt.Catalog().IsOffline()) {
      const auto prep = co_await rt.Catalog().PrepareForExecution({}, token);
      if (!prep.has_value()) {
        co_return std::unexpected(prep.error());
      }
      def = rt.Catalog().DefaultModel();
    }
    if (def.empty()) {
      if (rt.Inference().IsMock()) {
        co_return ResolvedModelTarget{
            .provider = "mock",
            .model_key = "mock/default",
            .info = std::nullopt,
        };
      }
      co_return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "No default model available; configure a provider or specify "
          "'model'");
    }
    const auto info = rt.Catalog().ResolveModel(def);
    std::string provider =
        info ? info->provider : rt.Catalog().ExtractProviderPrefix(def);
    if (provider.empty() && rt.Inference().IsMock()) {
      provider = "mock";
    }
    co_return ResolvedModelTarget{
        .provider = std::move(provider),
        .model_key = std::move(def),
        .info = info,
    };
  }

  // Explicit model slug: fail fast on unknown providers or unknown catalog
  // slugs.
  if (const pike::Status valid = rt.Catalog().ValidateModel(requested);
      !valid.has_value()) {
    co_return std::unexpected(valid.error());
  }

  const auto avail = rt.Catalog().AvailableModels();
  if (rt.Inference().IsMock()) {
    if (!avail.empty()) {
      const auto cli = pike::ai::ResolveCliModel(requested, avail);
      if (!cli.model.has_value()) {
        co_return pike::Fail(pike::ErrorCode::kNotFound,
                             "Unknown model '" + requested + "'");
      }
      co_return ResolvedModelTarget{
          .provider =
              cli.model->provider.empty() ? "mock" : cli.model->provider,
          .model_key = cli.model->provider.empty()
                           ? cli.model->id
                           : (cli.model->provider + "/" + cli.model->id),
          .info = cli.model,
      };
    }
    const auto info = rt.Catalog().ResolveModel(requested);
    co_return ResolvedModelTarget{
        .provider = info && !info->provider.empty() ? info->provider : "mock",
        .model_key = requested,
        .info = info,
    };
  }

  if (const auto cli = pike::ai::ResolveCliModel(requested, avail);
      cli.model.has_value()) {
    co_return ResolvedModelTarget{
        .provider = cli.model->provider,
        .model_key = cli.model->provider.empty()
                         ? cli.model->id
                         : (cli.model->provider + "/" + cli.model->id),
        .info = cli.model,
    };
  }

  // Allow explicit `<provider>/<id>` ONLY when that provider is
  // configured/ready with an empty catalog (e.g. offline/uncached custom
  // endpoint). When the provider already has a populated catalog, any
  // non-matching slug fails fast.
  const std::string prov_prefix = rt.Catalog().ExtractProviderPrefix(requested);
  if (!prov_prefix.empty()) {
    const bool provider_has_catalog =
        std::ranges::any_of(avail, [&](const pike::ai::ModelInfo& m) {
          return pike::EqualsIgnoreCaseAscii(m.provider, prov_prefix);
        });
    if (!provider_has_catalog) {
      const auto info = rt.Catalog().ResolveModel(requested);
      co_return ResolvedModelTarget{
          .provider =
              info && !info->provider.empty() ? info->provider : prov_prefix,
          .model_key = requested,
          .info = info,
      };
    }
  }

  co_return pike::Fail(pike::ErrorCode::kNotFound,
                       "Unknown model '" + requested + "'");
}

struct BuiltUserMessage {
  pike::ai::ModelMessage message{};
  bool has_inline_media{false};
};

pike::Result<BuiltUserMessage> BuildUserMessage(
    std::string_view prompt, const std::vector<LoadedAttachment>& attachments,
    const std::optional<pike::ai::ModelInfo>& model_info, bool force_text_only,
    std::vector<std::string>& warnings) {
  const bool has_text_prompt = pike::HasNonWhitespace(prompt);
  const bool known_modalities =
      model_info.has_value() && model_info->input_modalities_provenance !=
                                    pike::ai::MetadataProvenance::kUnknown;

  std::vector<pike::ai::ContentBlock> blocks;
  std::string text_notes;
  bool has_inline_media = false;
  bool stripped_image = false;
  bool stripped_pdf = false;

  for (const auto& att : attachments) {
    if (force_text_only || att.omitted_for_budget) {
      text_notes += att.is_pdf
                        ? ("\n[PDF attachment: " + att.ref.filename + "]")
                        : ("\n[Image attachment: " + att.ref.filename + "]");
      continue;
    }
    if (att.is_pdf) {
      if (known_modalities && !model_info->SupportsDocumentInput()) {
        if (!has_text_prompt) {
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "Model '" + model_info->id +
                                "' does not support PDF document input");
        }
        stripped_pdf = true;
        text_notes += "\n[PDF attachment: " + att.ref.filename + "]";
        continue;
      }
      blocks.push_back(pike::ai::DocumentBlock{
          .media_type = att.ref.mime_type,
          .data_base64 = att.data_base64,
          .filename = att.ref.filename,
          .page_count = att.ref.page_count,
      });
      has_inline_media = true;
    } else {
      if (known_modalities && !model_info->SupportsImageInput()) {
        if (!has_text_prompt) {
          return pike::Fail(
              pike::ErrorCode::kInvalidArgument,
              "Model '" + model_info->id + "' does not support image input");
        }
        stripped_image = true;
        text_notes += "\n[Image attachment: " + att.ref.filename + "]";
        continue;
      }
      blocks.push_back(pike::ai::ImageBlock{
          .data = att.data_base64,
          .mime_type = att.ref.mime_type,
      });
      has_inline_media = true;
    }
  }

  if (stripped_image) {
    warnings.push_back(
        "Active model does not declare image input support; stripped image "
        "attachments");
  }
  if (stripped_pdf) {
    warnings.push_back(
        "Active model does not declare document input support; downgraded PDF "
        "attachments to text references");
  }

  std::string combined_text{prompt};
  if (!text_notes.empty()) {
    combined_text += text_notes;
  }

  pike::ai::ModelMessage msg{.role = pike::ai::MessageRole::kUser};
  if (has_inline_media) {
    if (!combined_text.empty()) {
      blocks.insert(blocks.begin(), pike::ai::TextBlock{.text = combined_text});
    }
    msg.content = combined_text;
    msg.content_blocks = std::move(blocks);
  } else {
    msg.content = std::move(combined_text);
  }
  return BuiltUserMessage{
      .message = std::move(msg),
      .has_inline_media = has_inline_media,
  };
}

struct SingleStreamOutcome {
  std::string text{};
  std::string response_model{};
  std::optional<pike::ai::TokenUsage> usage{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  bool saw_finish{false};
  bool saw_tool_call{false};
};

pike::Task<pike::Result<SingleStreamOutcome>> RunSingleStreamOnce(
    pike::ai::ModelRuntime& rt, pike::ai::InferenceRequest req,
    pike::CancelToken token) {
  SingleStreamOutcome out{};
  const pike::Status st = co_await rt.Inference().Stream(
      std::move(req),
      [&out](const pike::ai::StreamEvent& ev) {
        std::visit(
            pike::Overloaded{
                [&](const pike::ai::TextDelta& d) { out.text += d.text; },
                [&](const pike::ai::ToolCallDelta&) {
                  out.saw_tool_call = true;
                },
                [&](const pike::ai::ToolCall&) { out.saw_tool_call = true; },
                [&](const pike::ai::TokenUsage& u) { out.usage = u; },
                [&](const pike::ai::StreamFinished& fin) {
                  out.saw_finish = true;
                  out.finish_reason = fin.reason;
                  if (!fin.response_model.empty()) {
                    out.response_model = fin.response_model;
                  }
                },
                [](const auto&) {},
            },
            ev);
      },
      std::move(token));
  if (!st.has_value()) {
    co_return std::unexpected(st.error());
  }
  co_return out;
}

// L1 §3 completion failures shared by direct Generate and investigation:
// length truncation is incomplete even when partial text parses, and refusal
// or filtering cannot report success.
pike::Status FinishReasonFailure(std::string_view label,
                                 pike::ai::FinishReason reason) {
  if (reason == pike::ai::FinishReason::kLength) {
    return pike::Fail(
        pike::ErrorCode::kProtocolError,
        std::string{label} +
            " reply is incomplete: generation hit the output token limit "
            "(finish reason: length)");
  }
  if (reason == pike::ai::FinishReason::kContentFilter) {
    return pike::Fail(
        pike::ErrorCode::kProtocolError,
        std::string{label} +
            " reply was refused or filtered (finish reason: content_filter)");
  }
  return pike::Ok();
}

// L1 §3 completion contract for Generate (applied to structured results by Q57
// and #349): refusal/filtering, tool-only or empty replies and missing
// termination cannot report success. Failures here never trigger another
// inference.
pike::Status ValidateGenerateCompletion(const SingleStreamOutcome& out) {
  if (!out.saw_finish) {
    return pike::Fail(pike::ErrorCode::kProtocolError,
                      "generate_text stream ended without a finish reason");
  }
  if (const auto st = FinishReasonFailure("generate_text", out.finish_reason);
      !st) {
    return std::unexpected(st.error());
  }
  if (out.saw_tool_call ||
      out.finish_reason == pike::ai::FinishReason::kToolCalls) {
    return pike::Fail(pike::ErrorCode::kProtocolError,
                      "generate_text reply contained tool calls instead of a "
                      "text answer");
  }
  if (pike::TrimAscii(out.text).empty()) {
    return pike::Fail(pike::ErrorCode::kProtocolError,
                      "generate_text reply was empty");
  }
  return pike::Ok();
}

pike::Task<pike::Result<GenerateTextResponse>> RunSingleShotWithRuntime(
    pike::ai::ModelRuntime& rt, const GenerateTextRequest& request,
    const ResolvedModelTarget& target, pike::ai::ThinkingLevel thinking,
    const std::optional<pike::ai::OutputSchema>& output_schema,
    const LoadedAttachments& loaded_attachments, pike::CancelToken token) {
  std::vector<std::string> base_warnings = loaded_attachments.warnings;
  std::vector<std::string> retry_warnings;
  bool force_text_only = false;
  bool prompt_enforced_schema = false;

  for (int attempt = 0; attempt < 3; ++attempt) {
    std::vector<std::string> attempt_warnings = base_warnings;
    PIKE_CO_ASSIGN_OR_RETURN(
        const BuiltUserMessage built_msg,
        BuildUserMessage(request.prompt, loaded_attachments.items, target.info,
                         force_text_only, attempt_warnings));
    for (const auto& w : retry_warnings) {
      attempt_warnings.push_back(w);
    }

    pike::ai::InferenceRequest inf_req{
        .model = target.model_key,
        .system = request.system_prompt.value_or(""),
        .messages = {built_msg.message},
        .sampling =
            pike::ai::SamplingParameters{
                .temperature = request.temperature,
                .max_tokens = request.max_tokens,
            },
        .thinking = thinking,
        .cache = {.retention = pike::ai::CacheRetention::kNone},
    };

    if (output_schema.has_value()) {
      if (!prompt_enforced_schema) {
        inf_req.output_schema = output_schema;
      } else {
        const std::string instr =
            BuildPromptEnforcedSchemaInstruction(*output_schema);
        if (inf_req.system.empty()) {
          inf_req.system = instr;
        } else {
          inf_req.system += "\n\n" + instr;
        }
      }
    }

    auto stream_res =
        co_await RunSingleStreamOnce(rt, std::move(inf_req), token);
    if (!stream_res.has_value()) {
      const pike::Error& err = stream_res.error();
      const bool has_text_prompt = pike::HasNonWhitespace(request.prompt);
      const bool can_retry_media =
          !force_text_only && built_msg.has_inline_media && has_text_prompt &&
          IsHttp400OrBadRequest(err);
      const bool can_retry_schema = !prompt_enforced_schema &&
                                    output_schema.has_value() &&
                                    IsHttp400OrBadRequest(err);

      if (can_retry_media &&
          (LooksLikeMediaRejection(err) ||
           (!can_retry_schema && !LooksLikeSchemaRejection(err)))) {
        force_text_only = true;
        retry_warnings.push_back(
            "Upstream rejected media attachments; retried text-only");
        continue;
      }
      if (can_retry_schema) {
        prompt_enforced_schema = true;
        retry_warnings.push_back(
            "Upstream rejected native output_schema; retried with "
            "prompt-enforced JSON");
        continue;
      }
      co_return std::unexpected(err);
    }

    const bool truncated =
        stream_res->finish_reason == pike::ai::FinishReason::kLength;
    if (!truncated || output_schema.has_value()) {
      const pike::Status completion = ValidateGenerateCompletion(*stream_res);
      if (!completion.has_value()) {
        co_return std::unexpected(completion.error());
      }
    }

    GenerateTextResponse resp{
        .text = std::move(stream_res->text),
        .provider = target.provider,
        .model = target.model_key,
        .warnings = std::move(attempt_warnings),
    };
    if (!stream_res->response_model.empty()) {
      resp.response_model = std::move(stream_res->response_model);
    }
    if (stream_res->usage.has_value()) {
      resp.usage = ConvertUsage(*stream_res->usage);
    }
    if (truncated) {
      resp.outcome = "truncated";
      co_return resp;
    }
    if (output_schema.has_value()) {
      PIKE_CO_ASSIGN_OR_RETURN(std::string canonical_json,
                               ParseSingleJsonValue(resp.text));
      resp.json = pike::json::RawJson{std::move(canonical_json)};
    }
    co_return resp;
  }

  co_return pike::Fail(pike::ErrorCode::kInternal,
                       "generate_text exhausted retry attempts");
}

struct InvestigateRunOutcome {
  bool finished{false};
  bool cancelled{false};
  bool hit_turn_limit{false};
  pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  std::string error_code{};
  std::string error_message{};
  std::string final_text{};
  std::string notes_transcript{};
  std::optional<GenerateUsageWire> usage{};
};

struct InvestigateBridgeState {
  pike::frontend::SessionChannel* channel{nullptr};
  std::uint32_t max_turns{kDefaultInvestigateMaxTurns};
  std::uint32_t assistant_turns{0U};
  InvestigateRunOutcome result{};
  std::move_only_function<void(InvestigateRunOutcome)> on_complete{};
  pike::session::ReadModelSubscription sub{};
};

pike::frontend::SessionChannel::Options BuildInvestigateChannelOptions(
    const std::string& resolved_cwd, const GenerateTextRequest& request,
    const GenerateInvestigateOptions& inv, pike::ai::ThinkingLevel thinking,
    const GenerateRuntimeOptions& options) {
  pike::tools::ExecutionPolicy policy{};
  policy.read_workspace = pike::tools::PolicyDisposition::kAllow;
  policy.read_outside_workspace = pike::tools::PolicyDisposition::kDeny;
  policy.edit_workspace = pike::tools::PolicyDisposition::kDeny;
  policy.edit_outside_workspace = pike::tools::PolicyDisposition::kDeny;
  policy.bash = pike::tools::PolicyDisposition::kDeny;
  policy.mcp_read_only = pike::tools::PolicyDisposition::kDeny;
  policy.mcp_mutating = pike::tools::PolicyDisposition::kDeny;
  policy.other_dynamic = pike::tools::PolicyDisposition::kDeny;
  policy.extra_read_roots = inv.extra_read_roots;
  policy.preset = "read_only_investigate";

  pike::frontend::SessionSpec spec{};
  spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  spec.cwd = resolved_cwd;
  spec.config_dir = options.config_dir;
  spec.offline = options.offline;
  spec.no_mcp = true;
  spec.mcp_mode = pike::session::SessionMcpMode::kDisabled;
  spec.allow_interactions = false;
  spec.no_context_files = true;
  spec.no_skills = true;
  spec.no_hooks = true;
  spec.no_prompt_templates = true;
  spec.no_themes = true;
  spec.project_trust_override = false;
  spec.tools = {"read", "grep", "find", "ls"};
  spec.execution_policy = std::move(policy);
  spec.thinking = thinking;
  if (request.model.has_value()) {
    const auto trimmed_m = pike::TrimAscii(*request.model);
    if (!trimmed_m.empty() &&
        !pike::EqualsIgnoreCaseAscii(trimmed_m, "default")) {
      spec.model = std::string{trimmed_m};
    }
  }
  if (request.system_prompt.has_value() && !request.system_prompt->empty()) {
    spec.system_prompt = *request.system_prompt;
  }

  return pike::frontend::SessionChannel::Options{
      .spec = std::move(spec),
      .async_mcp_startup = false,
      .prepare_exec_catalog = !options.offline,
      .has_ui = false,
      .shared_http_client = options.shared_http_client,
      .shared_offload_pool = options.shared_offload_pool,
  };
}

void HandleInvestigateEvent(InvestigateBridgeState& bridge,
                            const pike::session::ReadModelEvent& event) {
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (patch == nullptr) {
    return;
  }
  std::visit(
      pike::Overloaded{
          [&](const pike::session::RecordAppended& rec) {
            const auto* asst =
                std::get_if<pike::session::AssistantTurnRecord>(&rec.record);
            if (asst == nullptr) {
              return;
            }
            ++bridge.assistant_turns;
            if (!asst->text.empty()) {
              bridge.result.final_text = asst->text;
              if (!bridge.result.notes_transcript.empty()) {
                bridge.result.notes_transcript += "\n\n";
              }
              bridge.result.notes_transcript += asst->text;
            }
            if (asst->usage.has_value()) {
              AccumulateUsage(bridge.result.usage, *asst->usage);
            }
            if (asst->stop_reason == "length") {
              bridge.result.final_text = asst->text;
            } else if (bridge.assistant_turns >= bridge.max_turns &&
                       !asst->tool_calls.empty()) {
              bridge.result.hit_turn_limit = true;
              (void)bridge.channel->Submit(
                  pike::session::InterruptRun{.clear_user_queue = true});
            }
          },
          [&](const pike::session::RunFinished& fin) {
            bridge.result.finished = true;
            bridge.result.outcome = fin.outcome;
            bridge.result.finish_reason = fin.finish_reason;
            bridge.result.error_code = fin.error_code;
            bridge.result.error_message = fin.error_message;
            auto cb = std::exchange(bridge.on_complete, {});
            if (cb) {
              cb(std::move(bridge.result));
            }
          },
          [](const auto&) {},
      },
      patch->payload);
}

void MergeUsageTotals(std::optional<GenerateUsageWire>& dst,
                      const std::optional<GenerateUsageWire>& add) noexcept {
  if (!add.has_value()) {
    return;
  }
  if (!dst.has_value()) {
    dst = add;
    return;
  }
  dst->input += add->input;
  dst->output += add->output;
  dst->cache_read += add->cache_read;
  dst->cache_write += add->cache_write;
  dst->total_tokens += add->total_tokens;
}

pike::Task<pike::Result<GenerateTextResponse>> SynthesizeInvestigateSchema(
    pike::frontend::SessionChannel& channel, const GenerateTextRequest& request,
    const InvestigateRunOutcome& run_out, std::string active_provider,
    std::string active_model, pike::ai::ThinkingLevel thinking,
    const pike::ai::OutputSchema& output_schema,
    std::vector<std::string> warnings, pike::CancelToken token) {
  if (!run_out.hit_turn_limit) {
    if (auto direct_json = ParseSingleJsonValue(run_out.final_text);
        direct_json.has_value()) {
      co_return GenerateTextResponse{
          .text = run_out.final_text,
          .json = pike::json::RawJson{std::move(*direct_json)},
          .provider = std::move(active_provider),
          .model = std::move(active_model),
          .usage = run_out.usage,
          .warnings = std::move(warnings),
      };
    }
  }

  GenerateTextRequest synth_req{};
  synth_req.system_prompt = request.system_prompt;
  synth_req.prompt = pike::StrCat(
      {"Original task:\n", request.prompt, "\n\nInvestigation findings:\n",
       run_out.notes_transcript.empty() ? run_out.final_text
                                        : run_out.notes_transcript,
       "\n\nProduce the final structured JSON response."});
  synth_req.max_tokens = request.max_tokens;
  synth_req.temperature = request.temperature;

  ResolvedModelTarget synth_target{
      .provider = std::move(active_provider),
      .model_key = active_model.empty() ? "mock/default" : active_model,
      .info = channel.Models().Catalog().ResolveModel(active_model),
  };
  const pike::ai::ThinkingLevel clamped_synth_thinking =
      synth_target.info ? synth_target.info->ClampThinking(thinking) : thinking;
  LoadedAttachments empty_atts{};
  empty_atts.warnings = std::move(warnings);
  PIKE_CO_ASSIGN_OR_RETURN(
      auto synth_resp,
      co_await RunSingleShotWithRuntime(channel.Models(), synth_req,
                                        synth_target, clamped_synth_thinking,
                                        output_schema, empty_atts, token));
  MergeUsageTotals(synth_resp.usage, run_out.usage);
  co_return synth_resp;
}

pike::Task<pike::Result<GenerateTextResponse>> RunInvestigateCoroutine(
    pike::EventLoop& loop, const GenerateTextRequest& request,
    const GenerateInvestigateOptions& inv, pike::ai::ThinkingLevel thinking,
    const std::optional<pike::ai::OutputSchema>& output_schema,
    const LoadedAttachments& loaded_attachments,
    const GenerateRuntimeOptions& options, pike::CancelToken token) {
  std::error_code ec;
  const std::string resolved_cwd = pike::config::ExpandTilde(inv.cwd);
  if (!std::filesystem::is_directory(resolved_cwd, ec) || ec) {
    co_return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "investigate.cwd must be an existing directory: '" + inv.cwd + "'");
  }

  const std::uint32_t max_turns =
      std::clamp(inv.max_turns.value_or(kDefaultInvestigateMaxTurns), 1U,
                 kMaxInvestigateMaxTurns);

  auto ch_opts = BuildInvestigateChannelOptions(resolved_cwd, request, inv,
                                                thinking, options);
  PIKE_CO_ASSIGN_OR_RETURN(
      auto channel,
      pike::frontend::SessionChannel::OpenOnLoop(loop, std::move(ch_opts)));

  std::vector<pike::AttachmentInput> initial_attachments;
  std::string prompt_text = request.prompt;
  std::vector<std::string> warnings = loaded_attachments.warnings;
  for (const auto& att : loaded_attachments.items) {
    if (!att.omitted_for_budget && !att.data_base64.empty()) {
      initial_attachments.push_back(pike::AttachmentInput{
          .data = att.data_base64,
          .mime_type = att.ref.mime_type,
          .filename = att.ref.filename,
      });
    } else if (att.is_pdf) {
      prompt_text += "\n[PDF attachment: " + att.ref.filename + "]";
    } else {
      prompt_text += "\n[Image attachment: " + att.ref.filename + "]";
    }
  }

  auto bridge = std::make_shared<InvestigateBridgeState>();
  bridge->channel = channel.get();
  bridge->max_turns = max_turns;

  const InvestigateRunOutcome run_out =
      co_await pike::AwaitAsyncOp<InvestigateRunOutcome>(
          [bridge, prompt_text = std::move(prompt_text),
           initial_attachments = std::move(initial_attachments)](
              auto on_complete) mutable -> pike::AsyncOp {
            bridge->on_complete = std::move(on_complete);
            bridge->sub = bridge->channel->Subscribe(
                [bridge](const pike::session::ReadModelEvent& event) {
                  HandleInvestigateEvent(*bridge, event);
                });

            bridge->channel->SubmitPromptAsync(
                pike::session::SubmitPrompt{
                    .prompt = std::move(prompt_text),
                    .attachments = std::move(initial_attachments),
                },
                [bridge](pike::Status submitted) {
                  if (submitted || !bridge->on_complete) return;
                  bridge->result.finished = true;
                  bridge->result.outcome = pike::session::RunOutcome::kError;
                  bridge->result.error_code =
                      std::string{ErrorCodeSnakeName(submitted.error().code)};
                  bridge->result.error_message = submitted.error().message;
                  auto cb = std::exchange(bridge->on_complete, {});
                  cb(std::move(bridge->result));
                });

            return pike::AsyncOp{.cancel = [bridge]() {
              bridge->sub = {};
              if (bridge->channel != nullptr) {
                (void)bridge->channel->Submit(
                    pike::session::InterruptRun{.clear_user_queue = true});
              }
            }};
          },
          []() -> InvestigateRunOutcome { return {.cancelled = true}; }, token,
          pike::AsyncCancelMode::kImmediate);

  bridge->sub = {};
  bridge->channel = nullptr;

  if (run_out.cancelled) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "generate_text investigation cancelled");
  }
  if (!run_out.hit_turn_limit &&
      run_out.outcome == pike::session::RunOutcome::kError) {
    const auto code = pike::ErrorCodeFromName(run_out.error_code);
    co_return pike::Fail(
        code == pike::ErrorCode::kUnknown ? pike::ErrorCode::kInternal : code,
        run_out.error_message.empty() ? "investigation failed"
                                      : run_out.error_message);
  }
  if (!run_out.hit_turn_limit &&
      run_out.outcome == pike::session::RunOutcome::kAborted) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "generate_text investigation aborted");
  }
  // A structured result always requires a complete reply. Unstructured output
  // can carry the partial text and usage with an explicit truncated outcome.
  const bool truncated =
      run_out.outcome == pike::session::RunOutcome::kTruncated;
  if (!run_out.hit_turn_limit && (!truncated || output_schema.has_value())) {
    if (const auto st = FinishReasonFailure("generate_text investigation",
                                            run_out.finish_reason);
        !st) {
      co_return std::unexpected(st.error());
    }
    if (!pike::HasNonWhitespace(run_out.final_text)) {
      co_return pike::Fail(pike::ErrorCode::kProtocolError,
                           "generate_text investigation reply was empty");
    }
  }

  const auto& snap = channel->Snapshot();
  std::string active_provider = snap.provider;
  std::string active_model = snap.model;
  if (active_provider.empty() && channel->Models().Inference().IsMock()) {
    active_provider = "mock";
  }
  if (run_out.hit_turn_limit) {
    warnings.push_back("Investigation reached max_turns (" +
                       std::to_string(max_turns) + ")");
  }

  if (output_schema.has_value()) {
    co_return co_await SynthesizeInvestigateSchema(
        *channel, request, run_out, std::move(active_provider),
        std::move(active_model), thinking, *output_schema, std::move(warnings),
        token);
  }

  co_return GenerateTextResponse{
      .text = run_out.final_text,
      .provider = std::move(active_provider),
      .model = std::move(active_model),
      .usage = run_out.usage,
      .warnings = std::move(warnings),
      .outcome =
          truncated ? std::optional<std::string>{"truncated"} : std::nullopt,
  };
}

struct GenerateCliArgs {
  bool help{false};
  bool json_mode{false};
  bool offline{false};
  std::optional<std::string> prompt{};
  std::optional<std::string> model{};
  std::optional<std::string> system_prompt{};
  std::optional<std::string> thinking{};
  std::optional<std::string> max_tokens{};
  std::optional<std::string> temperature{};
  std::optional<std::string> timeout_ms{};
  std::vector<std::string> positionals{};
};

std::string EncodeGenerateCliErrorJson(const pike::Error& err) {
  const GenerateErrorWire wire = MakeGenerateErrorWire(err);
  pike::json::Writer w;
  w.BeginObject();
  w.Key("error");
  pike::json::ToJson(w, wire);
  w.EndObject();
  return w.Finish();
}

}  // namespace generate_detail

GenerateErrorWire MakeGenerateErrorWire(const pike::Error& err) {
  GenerateErrorWire out{
      .code = std::string{generate_detail::ErrorCodeSnakeName(err.code)},
      .message = generate_detail::RedactErrorMessage(err),
  };
  if (err.sys_or_http_code >= 100 && err.sys_or_http_code < 600) {
    out.http_status = err.sys_or_http_code;
  }
  return out;
}

pike::Task<pike::Result<GenerateTextResponse>> RunGenerateTextCoroutine(
    pike::EventLoop& loop, GenerateTextRequest request,
    GenerateRuntimeOptions options, pike::CancelToken token) {
  if (!pike::HasNonWhitespace(request.prompt) && request.attachments.empty()) {
    co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                         "generate_text requires non-empty 'prompt'");
  }

  pike::ai::ThinkingLevel thinking = pike::ai::ThinkingLevel::kOff;
  if (request.thinking.has_value() && !request.thinking->empty()) {
    const auto parsed = pike::ai::ParseThinkingLevel(*request.thinking);
    if (!parsed.has_value()) {
      co_return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Invalid thinking level '" + *request.thinking + "'");
    }
    thinking = *parsed;
  }

  if (request.max_tokens.has_value() && *request.max_tokens <= 0) {
    co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                         "max_tokens must be positive");
  }
  if (request.temperature.has_value() &&
      (!std::isfinite(*request.temperature) || *request.temperature < 0.0 ||
       *request.temperature > 2.0)) {
    co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                         "temperature must be between 0.0 and 2.0");
  }

  std::optional<pike::ai::OutputSchema> output_schema{};
  if (request.output_schema.has_value()) {
    PIKE_CO_ASSIGN_OR_RETURN(
        output_schema,
        generate_detail::ResolveOutputSchema(*request.output_schema));
  }

  // Combine caller CancelToken and optional timeout_ms into a local
  // CancelSource so either socket EOF, explicit cancellation, or timeout
  // aborts in-flight work cleanly.
  pike::CancelSource local_cancel;
  auto timed_out = std::make_shared<bool>(false);
  pike::CancelToken::Registration caller_cancel_reg;
  if (token.CanBeCancelled()) {
    caller_cancel_reg =
        token.OnCancel([&local_cancel]() { local_cancel.Cancel(); });
  }
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "generate_text cancelled");
  }

  const std::optional<std::uint64_t> effective_timeout_ms =
      request.investigate.has_value()
          ? std::optional<
                std::uint64_t>{request.investigate->timeout_ms.value_or(
                request.timeout_ms.value_or(
                    generate_detail::kDefaultInvestigateTimeoutMs))}
          : request.timeout_ms;

  pike::ScopedLoopTimer timeout_timer{loop};
  if (effective_timeout_ms.has_value() && *effective_timeout_ms > 0U) {
    timeout_timer.ScheduleAfter(
        std::chrono::milliseconds{*effective_timeout_ms},
        [timed_out, &local_cancel]() {
          *timed_out = true;
          local_cancel.Cancel();
        });
  }

  pike::CancelToken effective_token = local_cancel.Token();

  auto finalize_cancel = [&](pike::Result<GenerateTextResponse> res)
      -> pike::Result<GenerateTextResponse> {
    timeout_timer.Cancel();
    caller_cancel_reg.Reset();
    if (!res.has_value() && *timed_out) {
      return pike::Fail(pike::ErrorCode::kTimeout, "generate_text timed out");
    }
    if (!res.has_value() && token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "generate_text cancelled");
    }
    return res;
  };

  generate_detail::LoadedAttachments loaded_attachments;
  if (!request.attachments.empty()) {
    std::unique_ptr<pike::OffloadPool> owned_pool;
    auto* pool = options.shared_offload_pool;
    if (!pool) {
      PIKE_CO_ASSIGN_OR_RETURN(owned_pool, pike::OffloadPool::Create(loop));
      pool = owned_pool.get();
    }
    auto load = [inputs = std::move(request.attachments), effective_token]() {
      return generate_detail::LoadAndValidateAttachments(inputs,
                                                         effective_token);
    };
    auto loaded = co_await pool->RunOwned(std::move(load), effective_token);
    if (!loaded) co_return finalize_cancel(std::unexpected(loaded.error()));
    loaded_attachments = std::move(*loaded);
  }

  if (request.investigate.has_value()) {
    auto res = co_await generate_detail::RunInvestigateCoroutine(
        loop, request, *request.investigate, thinking, output_schema,
        loaded_attachments, options, effective_token);
    co_return finalize_cancel(std::move(res));
  }

  // Single-shot path: zero session allocation, zero JSONL persistence, zero
  // `.pike/` reads (`project_trusted = false`).
  std::unique_ptr<pike::HttpClient> owned_http;
  std::unique_ptr<pike::ai::ModelRuntime> owned_rt;
  pike::ai::ModelRuntime* rt_ptr = options.shared_runtime;
  if (rt_ptr == nullptr) {
    pike::HttpClient* http_ptr = options.shared_http_client;
    if (http_ptr == nullptr) {
      PIKE_CO_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                               pike::HttpClient::Create(loop));
      owned_http = std::make_unique<pike::HttpClient>(std::move(created_http));
      http_ptr = owned_http.get();
    }
    pike::ai::OpenOptions open_opts{
        .config_dir = options.config_dir,
        .data_dir = options.data_dir,
        .state_dir = options.state_dir,
        .project_trusted = false,
        .offline = options.offline,
        .allow_env_mock = options.allow_env_mock,
    };
    PIKE_CO_ASSIGN_OR_RETURN(
        pike::ai::ModelRuntime opened_rt,
        pike::ai::ModelRuntime::Open(*http_ptr, std::move(open_opts)));
    owned_rt = std::make_unique<pike::ai::ModelRuntime>(std::move(opened_rt));
    rt_ptr = owned_rt.get();
  }

  auto target_res = co_await generate_detail::ResolveModelTarget(
      *rt_ptr, request.model, effective_token);
  if (!target_res.has_value()) {
    co_return finalize_cancel(std::unexpected(target_res.error()));
  }

  const pike::ai::ThinkingLevel clamped_thinking =
      target_res->info.has_value() ? target_res->info->ClampThinking(thinking)
                                   : thinking;

  auto res = co_await generate_detail::RunSingleShotWithRuntime(
      *rt_ptr, request, *target_res, clamped_thinking, output_schema,
      loaded_attachments, effective_token);
  co_return finalize_cancel(std::move(res));
}

std::string FormatGenerateHelp() {
  std::string out =
      "Usage:\n"
      "  pike generate [--json] [--prompt <text>] [--model <m>] "
      "[--system-prompt <s>]\n"
      "                [--thinking <level>] [--max-tokens <n>] "
      "[--temperature <f>]\n"
      "                [--timeout-ms <ms>] [--offline]\n\n"
      "Options:\n";
  detail::AppendHelpRow(out, "-h, --help", "Show this help message and exit");
  detail::AppendHelpRow(
      out, "    --json",
      "Emit JSON result envelope; read JSON GenerateTextRequest from stdin if "
      "--prompt is omitted");
  detail::AppendHelpRow(out, "    --prompt <TEXT>", "Prompt text to generate");
  detail::AppendHelpRow(out, "    --model <MODEL>",
                        "Model slug (or 'default')");
  detail::AppendHelpRow(out, "    --system-prompt <TEXT>",
                        "Optional system prompt");
  detail::AppendHelpRow(out, "    --thinking <LEVEL>",
                        "Thinking level (default: off)");
  detail::AppendHelpRow(out, "    --max-tokens <N>",
                        "Maximum output token limit");
  detail::AppendHelpRow(out, "    --temperature <FLOAT>",
                        "Sampling temperature (0.0-2.0)");
  detail::AppendHelpRow(out, "    --timeout-ms <MS>",
                        "Caller deadline in milliseconds including attachments "
                        "(omitted: no caller deadline; gateway idle/transfer "
                        "limits still apply)");
  detail::AppendHelpRow(out, "    --offline", "Disable catalog network calls");
  out +=
      "\nStructured results:\n"
      "  With \"output_schema\" in a JSON request, the schema is forwarded "
      "natively and the reply must\n"
      "  be one complete JSON value (any JSON type) with only JSON whitespace "
      "around it; fences, prose\n"
      "  or extra values fail with exit 1. Pike checks syntax only and returns "
      "the value in \"json\";\n"
      "  validate full schema conformance yourself. Without \"output_schema\", "
      "--json only selects the\n"
      "  JSON output envelope and does not require model text to be JSON.\n";
  return out;
}

int RunGenerateCommand(std::span<const std::string_view> args) {
  generate_detail::GenerateCliArgs cli{};
  const std::vector<detail::ArgSpec> specs = {
      detail::ArgSpec::Flag("--help", &cli.help, "-h"),
      detail::ArgSpec::Flag("--json", &cli.json_mode),
      detail::ArgSpec::Flag("--offline", &cli.offline),
      detail::ArgSpec::Opt("--prompt", &cli.prompt, "TEXT"),
      detail::ArgSpec::Opt("--model", &cli.model, "MODEL"),
      detail::ArgSpec::Opt("--system-prompt", &cli.system_prompt, "TEXT"),
      detail::ArgSpec::Opt("--thinking", &cli.thinking, "LEVEL"),
      detail::ArgSpec::Opt("--max-tokens", &cli.max_tokens, "N"),
      detail::ArgSpec::Opt("--temperature", &cli.temperature, "FLOAT"),
      detail::ArgSpec::Opt("--timeout-ms", &cli.timeout_ms, "MS"),
  };

  auto fail_out = [&](const pike::Error& err, int code) -> int {
    if (cli.json_mode) {
      detail::EmitOut(generate_detail::EncodeGenerateCliErrorJson(err));
    } else {
      detail::EmitErr(err.message);
    }
    return code;
  };

  const auto parsed =
      detail::ParseArgs(args, specs,
                        detail::ParseArgsConfig{
                            .stop_on_help = true,
                            .allow_positionals = true,
                            .error_style = detail::ArgErrorStyle::kSubcommand,
                        });
  if (!parsed.has_value()) {
    return fail_out(parsed.error(), 2);
  }
  if (cli.help || parsed->help_requested) {
    detail::EmitOut(FormatGenerateHelp());
    return 0;
  }
  cli.positionals = parsed->positionals;

  GenerateTextRequest req{};
  const bool has_cli_prompt =
      cli.prompt.has_value() || !cli.positionals.empty();
  if (cli.json_mode && !has_cli_prompt) {
    if (::isatty(STDIN_FILENO) != 0) {
      return fail_out(
          pike::MakeError(pike::ErrorCode::kInvalidArgument,
                          "pike generate --json requires JSON on stdin or "
                          "--prompt"),
          2);
    }
    const auto stdin_text = detail::ReadAllFromFd(STDIN_FILENO, "stdin");
    if (!stdin_text.has_value()) {
      return fail_out(stdin_text.error(), 2);
    }
    constexpr pike::json::DecodePolicy kStrictPolicy{
        .unknown_keys = pike::json::UnknownKeyPolicy::kReject,
        .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
    };
    const auto decoded =
        pike::json::FromJsonString(*stdin_text, req, kStrictPolicy);
    if (!decoded.has_value()) {
      return fail_out(decoded.error(), 2);
    }
  } else {
    if (cli.prompt.has_value()) {
      req.prompt = *cli.prompt;
    } else if (!cli.positionals.empty()) {
      req.prompt = detail::JoinStrings(cli.positionals, " ");
    } else if (::isatty(STDIN_FILENO) == 0) {
      const auto stdin_text = detail::ReadAllFromFd(STDIN_FILENO, "stdin");
      if (!stdin_text.has_value()) {
        return fail_out(stdin_text.error(), 2);
      }
      req.prompt = std::string{pike::TrimAscii(*stdin_text)};
    }
  }

  if (cli.model.has_value()) req.model = *cli.model;
  if (cli.system_prompt.has_value()) req.system_prompt = *cli.system_prompt;
  if (cli.thinking.has_value()) req.thinking = *cli.thinking;
  if (cli.max_tokens.has_value()) {
    const auto v = detail::ParseUnsignedInt<std::int32_t>(*cli.max_tokens);
    if (!v.has_value() || *v <= 0) {
      return fail_out(
          pike::MakeError(pike::ErrorCode::kInvalidArgument,
                          "Invalid --max-tokens: '" + *cli.max_tokens + "'"),
          2);
    }
    req.max_tokens = v;
  }
  if (cli.temperature.has_value()) {
    double v = 0.0;
    const auto sv = pike::TrimAscii(*cli.temperature);
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (sv.empty() || ec != std::errc{} || ptr != sv.data() + sv.size() ||
        !std::isfinite(v)) {
      return fail_out(
          pike::MakeError(pike::ErrorCode::kInvalidArgument,
                          "Invalid --temperature: '" + *cli.temperature + "'"),
          2);
    }
    req.temperature = v;
  }
  if (cli.timeout_ms.has_value()) {
    const auto v = detail::ParseUnsignedInt<std::uint64_t>(*cli.timeout_ms);
    if (!v.has_value() || *v == 0U) {
      return fail_out(
          pike::MakeError(pike::ErrorCode::kInvalidArgument,
                          "Invalid --timeout-ms: '" + *cli.timeout_ms + "'"),
          2);
    }
    req.timeout_ms = v;
  }

  pike::EventLoop loop;

  GenerateRuntimeOptions rt_opts{
      .offline = cli.offline,
      .allow_env_mock = true,
  };

  std::optional<pike::Result<GenerateTextResponse>> result;
  const pike::OpId done_op = loop.CreateOp();
  const auto loop_deadline =
      pike::EventLoop::Now() +
      (req.timeout_ms.has_value()
           ? std::chrono::milliseconds{*req.timeout_ms + 30'000U}
           : std::chrono::minutes{10});
  pike::AsyncOp started = pike::StartTask(
      loop, RunGenerateTextCoroutine(loop, std::move(req), std::move(rt_opts)),
      [&result, &loop, done_op](pike::Result<GenerateTextResponse> res) {
        result.emplace(std::move(res));
        loop.Complete(done_op);
      });
  if (!result.has_value()) {
    const auto wait_st = loop.RunUntil(done_op, loop_deadline);
    if (!wait_st.has_value()) {
      started.Cancel();
      return fail_out(wait_st.error(), 1);
    }
  }

  if (!result.has_value()) {
    return fail_out(pike::MakeError(pike::ErrorCode::kInternal,
                                    "generate_text completed without a result"),
                    1);
  }
  if (!result->has_value()) {
    return fail_out(result->error(), 1);
  }

  if (cli.json_mode) {
    detail::EmitOut(pike::json::ToJsonString(**result));
  } else {
    detail::EmitOut((*result)->text);
  }
  if ((*result)->outcome == "truncated") {
    if (!cli.json_mode)
      detail::EmitErr("Warning: response truncated at the output token limit");
    return 1;
  }
  return 0;
}

}  // namespace pike::cli
