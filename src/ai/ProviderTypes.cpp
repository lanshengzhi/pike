#include "pike/ai/ProviderTypes.hpp"

#include "pike/support/StringUtils.hpp"

#include <array>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>

namespace pike::ai {
namespace {

constexpr std::array<ProviderPreset, 4> kProviderPresets = {{
    {
        .name = "anthropic",
        .protocol = ProviderProtocol::kAnthropicMessages,
        .default_base_url = "https://api.anthropic.com",
        .primary_api_key_env = "ANTHROPIC_API_KEY",
        .fallback_api_key_env = "",
    },
    {
        .name = "openai",
        .protocol = ProviderProtocol::kOpenAiResponses,
        .default_base_url = "https://api.openai.com",
        .primary_api_key_env = "OPENAI_API_KEY",
        .fallback_api_key_env = "",
    },
    {
        .name = "gemini",
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .default_base_url = "https://generativelanguage.googleapis.com",
        .primary_api_key_env = "GEMINI_API_KEY",
        .fallback_api_key_env = "GOOGLE_API_KEY",
    },
    {
        .name = "openrouter",
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .default_base_url = "https://openrouter.ai/api/v1",
        .primary_api_key_env = "OPENROUTER_API_KEY",
        .fallback_api_key_env = "",
    },
}};

bool IsAllAsciiDigits(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  for (const char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

bool ContainsAsciiWhitespace(std::string_view s) noexcept {
  for (const char ch : s) {
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      return true;
    }
  }
  return false;
}

std::string ReadEnvNonEmpty(const char* name) {
  if (name == nullptr || *name == '\0') {
    return {};
  }
  const char* val = std::getenv(name);
  return (val != nullptr && *val != '\0') ? std::string{val} : std::string{};
}

std::string FormatInvalidProtocolReason(std::string_view provider_name,
                                        std::string_view raw_protocol) {
  return "Invalid protocol '" + std::string{raw_protocol} + "' for provider '" +
         std::string{provider_name} +
         "': expected anthropic_messages, openai_responses, "
         "gemini_generate_content, or openai_chat_completions";
}

bool StartsWithIgnoreCase(std::string_view text,
                          std::string_view prefix) noexcept {
  return text.size() >= prefix.size() &&
         ai_detail::EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool MatchesOpenAiShortPrefix(std::string_view text,
                              std::string_view prefix) noexcept {
  if (!StartsWithIgnoreCase(text, prefix)) {
    return false;
  }
  if (text.size() == prefix.size()) {
    return true;
  }
  const char next = text[prefix.size()];
  return next == '-' || next == '.' || next == '_' || next == ':';
}

}  // namespace

std::string_view ProviderProtocolName(ProviderProtocol protocol) noexcept {
  switch (protocol) {
    case ProviderProtocol::kAnthropicMessages:
      return "anthropic_messages";
    case ProviderProtocol::kOpenAiResponses:
      return "openai_responses";
    case ProviderProtocol::kGeminiGenerateContent:
      return "gemini_generate_content";
    case ProviderProtocol::kOpenAiChatCompletions:
      return "openai_chat_completions";
  }
  return "anthropic_messages";
}

std::optional<ProviderProtocol> ParseProviderProtocol(
    std::string_view value) noexcept {
  if (value == "anthropic_messages") {
    return ProviderProtocol::kAnthropicMessages;
  }
  if (value == "openai_responses") {
    return ProviderProtocol::kOpenAiResponses;
  }
  if (value == "gemini_generate_content") {
    return ProviderProtocol::kGeminiGenerateContent;
  }
  if (value == "openai_chat_completions") {
    return ProviderProtocol::kOpenAiChatCompletions;
  }
  return std::nullopt;
}

std::string_view ProtocolWireApiName(ProviderProtocol protocol) noexcept {
  switch (protocol) {
    case ProviderProtocol::kAnthropicMessages:
      return "anthropic-messages";
    case ProviderProtocol::kOpenAiResponses:
      return "openai-responses";
    case ProviderProtocol::kGeminiGenerateContent:
      return "google-generative-ai";
    case ProviderProtocol::kOpenAiChatCompletions:
      return "openai-completions";
  }
  return "openai-completions";
}

std::span<const ProviderPreset> ProviderPresets() noexcept {
  return kProviderPresets;
}

const ProviderPreset* FindProviderPreset(std::string_view name) noexcept {
  for (const ProviderPreset& preset : kProviderPresets) {
    if (preset.name == name) {
      return &preset;
    }
  }
  return nullptr;
}

std::string_view DefaultBaseUrlForProtocol(ProviderProtocol protocol) noexcept {
  for (const ProviderPreset& preset : kProviderPresets) {
    if (preset.protocol == protocol) {
      return preset.default_base_url;
    }
  }
  return "https://openrouter.ai/api/v1";
}

pike::Status ValidateProviderName(std::string_view name) {
  const std::string_view trimmed = pike::TrimAscii(name);
  if (trimmed.empty() || trimmed.size() != name.size()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider name must be non-empty without leading or "
                      "trailing whitespace");
  }
  for (const char ch : trimmed) {
    const auto c = static_cast<unsigned char>(ch);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || ch == '-' || ch == '_' ||
                    ch == '.';
    if (!ok) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Provider name '" + std::string{name} +
              "' may contain only letters, digits, '-', '_', and '.'");
    }
  }
  return pike::Ok();
}

pike::Status ValidateEnvVarName(std::string_view name) {
  if (name.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Environment variable name must not be empty");
  }
  const auto is_alpha = [](char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
  };
  const auto is_alnum = [&](char ch) noexcept {
    return is_alpha(ch) || (ch >= '0' && ch <= '9');
  };
  if (!is_alpha(name.front())) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Invalid environment variable name '" + std::string{name} + "'");
  }
  for (std::size_t i = 1; i < name.size(); ++i) {
    if (!is_alnum(name[i])) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Invalid environment variable name '" + std::string{name} + "'");
    }
  }
  return pike::Ok();
}

pike::Result<ProviderUrlCheck> ValidateAndNormalizeUrl(
    std::string_view raw_url, bool allow_insecure_http) {
  const std::string_view trimmed = pike::TrimAscii(raw_url);
  if (trimmed.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL must not be empty");
  }
  if (ContainsAsciiWhitespace(trimmed)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL must not contain whitespace: '" +
                          std::string{trimmed} + "'");
  }

  std::string scheme;
  std::string_view rest;
  if (StartsWithIgnoreCase(trimmed, "http://")) {
    scheme = "http://";
    rest = trimmed.substr(7);
  } else if (StartsWithIgnoreCase(trimmed, "https://")) {
    scheme = "https://";
    rest = trimmed.substr(8);
  } else {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL must start with https:// or http:// (got '" +
            std::string{trimmed} + "')");
  }

  const std::size_t path_start = rest.find_first_of("/?#");
  const std::string_view authority =
      path_start == std::string_view::npos ? rest : rest.substr(0, path_start);
  if (authority.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL is missing a host: '" + std::string{trimmed} + "'");
  }

  std::string_view host_port = authority;
  if (const std::size_t at_pos = host_port.rfind('@');
      at_pos != std::string_view::npos) {
    host_port = host_port.substr(at_pos + 1);
  }
  if (host_port.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL is missing a host: '" + std::string{trimmed} + "'");
  }
  if (host_port.front() == '[') {
    const std::size_t close_bracket = host_port.find(']');
    if (close_bracket == std::string_view::npos || close_bracket <= 1) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Provider URL has an invalid IPv6 host: '" +
                            std::string{trimmed} + "'");
    }
  } else if (host_port.front() == ':') {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL is missing a host before port: '" +
                          std::string{trimmed} + "'");
  }

  std::string normalized = scheme + std::string{rest};
  while (normalized.size() > scheme.size() + authority.size() &&
         normalized.back() == '/') {
    normalized.pop_back();
  }

  const bool is_loopback = IsLoopbackUrl(normalized);
  const bool is_insecure_http = (scheme == "http://" && !is_loopback);
  if (is_insecure_http && !allow_insecure_http) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Refusing plaintext http:// for non-loopback endpoint '" + normalized +
            "'. Use https:// or pass --allow-insecure-http to explicitly opt "
            "in.");
  }

  return ProviderUrlCheck{
      .normalized_url = std::move(normalized),
      .is_loopback = is_loopback,
      .is_insecure_http = is_insecure_http,
  };
}

ProviderProtocol InferDefaultProtocol(
    std::string_view provider_name, std::string_view normalized_url) noexcept {
  if (const auto* preset = FindProviderPreset(provider_name);
      preset != nullptr) {
    return preset->protocol;
  }
  const std::string lower = pike::ToLowerAscii(normalized_url);
  if (lower.find("api.anthropic.com") != std::string::npos) {
    return ProviderProtocol::kAnthropicMessages;
  }
  if (lower.find("generativelanguage.googleapis.com") != std::string::npos) {
    return ProviderProtocol::kGeminiGenerateContent;
  }
  if (lower.find("api.openai.com") != std::string::npos) {
    return ProviderProtocol::kOpenAiResponses;
  }
  return ProviderProtocol::kOpenAiChatCompletions;
}

std::string_view InferProviderPresetFromModelId(
    std::string_view model_id) noexcept {
  const std::string_view trimmed = pike::TrimAscii(model_id);
  if (trimmed.empty()) {
    return {};
  }
  if (StartsWithIgnoreCase(trimmed, "claude-")) {
    return "anthropic";
  }
  if (StartsWithIgnoreCase(trimmed, "gpt-") ||
      MatchesOpenAiShortPrefix(trimmed, "o1") ||
      MatchesOpenAiShortPrefix(trimmed, "o3") ||
      MatchesOpenAiShortPrefix(trimmed, "o4") ||
      StartsWithIgnoreCase(trimmed, "codex-")) {
    return "openai";
  }
  if (StartsWithIgnoreCase(trimmed, "gemini-")) {
    return "gemini";
  }
  return {};
}

std::string_view ProviderAuthSourceName(ProviderAuthSource source) noexcept {
  switch (source) {
    case ProviderAuthSource::kMissing:
      return "missing";
    case ProviderAuthSource::kDirect:
      return "direct";
    case ProviderAuthSource::kEnv:
      return "env";
    case ProviderAuthSource::kStored:
      return "stored";
    case ProviderAuthSource::kHeader:
      return "header";
    case ProviderAuthSource::kLoopback:
      return "loopback";
  }
  return "missing";
}

bool IsLoopbackUrl(std::string_view url) noexcept {
  const std::string_view trimmed = pike::TrimAscii(url);
  std::string_view rest;
  if (StartsWithIgnoreCase(trimmed, "http://")) {
    rest = trimmed.substr(7);
  } else if (StartsWithIgnoreCase(trimmed, "https://")) {
    rest = trimmed.substr(8);
  } else {
    return false;
  }

  const std::size_t auth_end = rest.find_first_of("/?#");
  std::string_view authority =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  if (const std::size_t at_pos = authority.rfind('@');
      at_pos != std::string_view::npos) {
    authority = authority.substr(at_pos + 1);
  }
  if (authority.empty()) {
    return false;
  }

  if (authority.front() == '[') {
    const std::size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) {
      return false;
    }
    const std::string_view ipv6_host = authority.substr(1, close_bracket - 1);
    const std::string_view after_bracket = authority.substr(close_bracket + 1);
    if (!after_bracket.empty() &&
        (after_bracket.front() != ':' ||
         !IsAllAsciiDigits(after_bracket.substr(1)))) {
      return false;
    }
    return ipv6_host == "::1";
  }

  std::string_view host = authority;
  if (const std::size_t colon = authority.find(':');
      colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    if (!IsAllAsciiDigits(authority.substr(colon + 1))) {
      return false;
    }
  }
  return ai_detail::EqualsIgnoreCase(host, "localhost") || host == "127.0.0.1";
}

bool HasExplicitAuthHeader(
    const std::map<std::string, std::string>& extra_headers) noexcept {
  for (const auto& [name, value] : extra_headers) {
    if (pike::TrimAscii(value).empty()) {
      continue;
    }
    if (ai_detail::EqualsIgnoreCase(name, "authorization") ||
        ai_detail::EqualsIgnoreCase(name, "x-api-key") ||
        ai_detail::EqualsIgnoreCase(name, "x-goog-api-key") ||
        ai_detail::EqualsIgnoreCase(name, "api-key")) {
      return true;
    }
  }
  return false;
}

ProviderAuthResolution ResolveProviderAuth(std::string_view provider_name,
                                           const ProviderRouteConfig& route) {
  if (!route.protocol.has_value()) {
    return ProviderAuthResolution{
        .api_key = {},
        .required = true,
        .source = ProviderAuthSource::kMissing,
        .missing_hint =
            FormatInvalidProtocolReason(provider_name, route.protocol_name),
    };
  }

  if (!route.api_key.empty()) {
    return ProviderAuthResolution{
        .api_key = route.api_key,
        .required = true,
        .source = ProviderAuthSource::kDirect,
    };
  }

  const ProviderPreset* preset = FindProviderPreset(provider_name);
  const std::string primary_env =
      !route.api_key_env.empty() ? route.api_key_env
      : (preset != nullptr && !preset->primary_api_key_env.empty())
          ? std::string{preset->primary_api_key_env}
          : std::string{};
  const bool has_fallback_env = preset != nullptr &&
                                !preset->fallback_api_key_env.empty() &&
                                primary_env == preset->primary_api_key_env;

  if (!primary_env.empty()) {
    const std::string from_primary = ReadEnvNonEmpty(primary_env.c_str());
    if (!from_primary.empty()) {
      return ProviderAuthResolution{
          .api_key = from_primary,
          .required = true,
          .source = ProviderAuthSource::kEnv,
      };
    }
    if (has_fallback_env) {
      const std::string fallback_name{preset->fallback_api_key_env};
      const std::string fallback = ReadEnvNonEmpty(fallback_name.c_str());
      if (!fallback.empty()) {
        return ProviderAuthResolution{
            .api_key = fallback,
            .required = true,
            .source = ProviderAuthSource::kEnv,
        };
      }
    }
  }

  if (!route.stored_api_key.empty()) {
    return ProviderAuthResolution{
        .api_key = route.stored_api_key,
        .required = true,
        .source = ProviderAuthSource::kStored,
    };
  }

  if (HasExplicitAuthHeader(route.extra_headers)) {
    return ProviderAuthResolution{
        .api_key = {},
        .required = false,
        .source = ProviderAuthSource::kHeader,
    };
  }

  const std::string_view effective_base =
      route.base_url.empty() ? DefaultBaseUrlForProtocol(*route.protocol)
                             : std::string_view{route.base_url};
  if (route.api_key_env.empty() && IsLoopbackUrl(effective_base)) {
    return ProviderAuthResolution{
        .api_key = {},
        .required = false,
        .source = ProviderAuthSource::kLoopback,
    };
  }

  std::string hint;
  if (!primary_env.empty()) {
    hint = "Missing API key for provider '" + std::string{provider_name} +
           "': set " + primary_env;
    if (has_fallback_env) {
      hint += " or ";
      hint += preset->fallback_api_key_env;
    }
    hint +=
        " in the environment or store a credential with 'pike provider "
        "login " +
        std::string{provider_name} + "'";
  } else {
    hint = "Missing API key for provider '" + std::string{provider_name} +
           "': configure providers." + std::string{provider_name} +
           ".api_key_env in config.json or store a credential with 'pike "
           "provider login " +
           std::string{provider_name} + "'";
  }
  return ProviderAuthResolution{
      .api_key = {},
      .required = true,
      .source = ProviderAuthSource::kMissing,
      .missing_hint = std::move(hint),
  };
}

}  // namespace pike::ai
