#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {
namespace model_types_detail {

using pike::ToLowerAscii;
using pike::TrimAscii;

constexpr std::array<ProviderPreset, 4> kProviderPresets = {{
    {"anthropic", ProviderProtocol::kAnthropicMessages,
     "https://api.anthropic.com", "ANTHROPIC_API_KEY", ""},
    {"openai", ProviderProtocol::kOpenAiResponses, "https://api.openai.com",
     "OPENAI_API_KEY", ""},
    {"gemini", ProviderProtocol::kGeminiGenerateContent,
     "https://generativelanguage.googleapis.com", "GEMINI_API_KEY",
     "GOOGLE_API_KEY"},
    {"openrouter", ProviderProtocol::kOpenAiChatCompletions,
     "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", ""},
}};

struct ProtocolRow {
  ProviderProtocol protocol;
  std::string_view name;
  std::string_view wire_api;
};

constexpr std::array<ProtocolRow, 4> kProtocols = {{
    {ProviderProtocol::kAnthropicMessages, "anthropic_messages",
     "anthropic-messages"},
    {ProviderProtocol::kOpenAiResponses, "openai_responses",
     "openai-responses"},
    {ProviderProtocol::kGeminiGenerateContent, "gemini_generate_content",
     "google-generative-ai"},
    {ProviderProtocol::kOpenAiChatCompletions, "openai_chat_completions",
     "openai-completions"},
}};

bool IsAllDigits(std::string_view s) noexcept {
  return !s.empty() &&
         std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

bool StartsWithIgnoreCase(std::string_view text,
                          std::string_view prefix) noexcept {
  return text.size() >= prefix.size() &&
         ai_detail::EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool MatchesShortPrefix(std::string_view text,
                        std::string_view prefix) noexcept {
  if (!StartsWithIgnoreCase(text, prefix)) return false;
  if (text.size() == prefix.size()) return true;
  const char c = text[prefix.size()];
  return c == '-' || c == '.' || c == '_' || c == ':';
}

std::string ReadEnvNonEmpty(const char* name) {
  if (name == nullptr || *name == '\0') return {};
  const char* val = std::getenv(name);
  return (val != nullptr && *val != '\0') ? std::string{val} : std::string{};
}

// ---- ModelResolver helpers ----

struct SplitThinking {
  std::string_view base;
  ThinkingLevel level;
};

std::optional<SplitThinking> SplitThinkingSuffix(std::string_view text) {
  const std::size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) return std::nullopt;
  const std::string_view suffix = text.substr(colon + 1);
  const auto parsed = ParseThinkingLevel(suffix);
  if (!parsed || ThinkingLevelName(*parsed) != suffix) return std::nullopt;
  return SplitThinking{text.substr(0, colon), *parsed};
}

bool IsAliasModelId(std::string_view id) {
  return id.ends_with("-latest") || id.size() < 9 || id[id.size() - 9] != '-' ||
         !IsAllDigits(id.substr(id.size() - 8));
}

const ModelInfo* BestFuzzyMatch(const std::vector<const ModelInfo*>& matches) {
  if (matches.empty()) return nullptr;
  std::vector<const ModelInfo*> pool;
  for (const ModelInfo* m : matches) {
    if (IsAliasModelId(m->id)) pool.push_back(m);
  }
  const auto& src = pool.empty() ? matches : pool;
  return *std::ranges::max_element(src, {}, &ModelInfo::id);
}

struct SplitProvider {
  std::string provider, model_text;
};

std::optional<SplitProvider> SplitProviderPrefix(
    std::string_view text, std::span<const ModelInfo> models) {
  const std::string lower = ToLowerAscii(text);
  std::optional<SplitProvider> best;
  for (const ModelInfo& m : models) {
    if (m.provider.empty()) continue;
    const std::string prefix = ToLowerAscii(TrimAscii(m.provider));
    if (prefix.empty() ||
        (best && best->provider.size() >= m.provider.size())) {
      continue;
    }
    const std::size_t slash = lower.find('/', prefix.size());
    if (slash == std::string::npos ||
        TrimAscii(std::string_view{lower}.substr(0, slash)) != prefix) {
      continue;
    }
    if (const auto rest = TrimAscii(text.substr(slash + 1)); !rest.empty()) {
      best = SplitProvider{m.provider, std::string{rest}};
    }
  }
  return best;
}

bool MatchBracketClass(std::string_view spec, char tc) {
  bool negate = false;
  std::size_t idx = 0;
  if (idx < spec.size() && (spec[idx] == '!' || spec[idx] == '^')) {
    negate = true;
    ++idx;
  }
  bool matched = false;
  while (idx < spec.size()) {
    if (idx + 2 < spec.size() && spec[idx + 1] == '-') {
      matched = matched || (tc >= spec[idx] && tc <= spec[idx + 2]);
      idx += 3;
    } else {
      matched = matched || (tc == spec[idx++]);
    }
  }
  return negate ? !matched : matched;
}

bool GlobMatchImpl(std::string_view pat, std::size_t pi, std::string_view text,
                   std::size_t ti) {
  while (pi < pat.size()) {
    const char pc = pat[pi];
    if (pc == '*') {
      while (pi < pat.size() && pat[pi] == '*') ++pi;
      if (pi == pat.size()) return true;
      for (std::size_t k = ti; k <= text.size(); ++k) {
        if (GlobMatchImpl(pat, pi, text, k)) return true;
      }
      return false;
    }
    if (ti >= text.size()) return false;
    if (pc == '?') {
      ++pi;
      ++ti;
    } else if (pc == '[') {
      if (const std::size_t close = pat.find(']', pi + 1);
          close != std::string_view::npos) {
        if (!MatchBracketClass(pat.substr(pi + 1, close - pi - 1), text[ti])) {
          return false;
        }
        pi = close + 1;
        ++ti;
      } else if (pc != text[ti++]) {
        return false;
      } else {
        ++pi;
      }
    } else if (pc != text[ti++]) {
      return false;
    } else {
      ++pi;
    }
  }
  return ti == text.size();
}

enum class RefStatus { kResolved, kAmbiguous, kNotFound };

struct RefMatch {
  RefStatus status{RefStatus::kNotFound};
  std::vector<const ModelInfo*> candidates{};
  std::optional<ThinkingLevel> thinking_level{};
  std::string warning{};
};

std::string QualifiedModelKey(const ModelInfo& m) {
  return m.provider.empty() ? m.id : (m.provider + "/" + m.id);
}

RefMatch MatchDirectReference(std::string_view text,
                              std::span<const ModelInfo> models, bool fuzzy) {
  const std::string lower = ToLowerAscii(text);
  std::vector<const ModelInfo*> raw;
  for (const auto& m : models) {
    if (ToLowerAscii(m.id) == lower) raw.push_back(&m);
  }
  if (const auto split = SplitProviderPrefix(text, models)) {
    std::vector<const ModelInfo*> pmodels;
    const std::string lm = ToLowerAscii(split->model_text);
    for (const auto& m : models) {
      if (m.provider != split->provider) continue;
      if (ToLowerAscii(m.id) == lm) return {RefStatus::kResolved, {&m}};
      pmodels.push_back(&m);
    }
    for (const auto* m : raw) {
      if (m->provider == split->provider) return {RefStatus::kResolved, {m}};
    }
    if (fuzzy) {
      std::vector<const ModelInfo*> sub;
      for (const auto* m : pmodels) {
        if (ToLowerAscii(m->id).find(lm) != std::string::npos ||
            (!m->name.empty() &&
             ToLowerAscii(m->name).find(lm) != std::string::npos)) {
          sub.push_back(m);
        }
      }
      if (const auto* best = BestFuzzyMatch(sub)) {
        return {RefStatus::kResolved, {best}};
      }
    }
  }
  if (!raw.empty()) {
    std::set<std::string> provs;
    for (const auto* m : raw) provs.insert(m->provider);
    if (provs.size() <= 1) return {RefStatus::kResolved, {raw.front()}};
    return {RefStatus::kAmbiguous, raw};
  }
  return {};
}

RefMatch ResolveReferenceImpl(std::string_view text,
                              std::span<const ModelInfo> models, bool fuzzy,
                              bool lenient_thinking) {
  if (auto direct = MatchDirectReference(text, models, fuzzy);
      direct.status != RefStatus::kNotFound) {
    return direct;
  }
  if (fuzzy) {
    const std::string needle = ToLowerAscii(text);
    std::vector<const ModelInfo*> matches;
    for (const auto& m : models) {
      if (ToLowerAscii(m.id).find(needle) != std::string::npos ||
          (!m.name.empty() &&
           ToLowerAscii(m.name).find(needle) != std::string::npos)) {
        matches.push_back(&m);
      }
    }
    if (const auto* best = BestFuzzyMatch(matches)) {
      std::vector<const ModelInfo*> tied;
      std::set<std::string> provs;
      for (const auto* m : matches) {
        if (m->id == best->id) {
          tied.push_back(m);
          provs.insert(m->provider);
        }
      }
      return provs.size() <= 1 ? RefMatch{RefStatus::kResolved, {best}}
                               : RefMatch{RefStatus::kAmbiguous, tied};
    }
  }
  if (const auto th = SplitThinkingSuffix(text)) {
    auto inner =
        ResolveReferenceImpl(th->base, models, fuzzy, lenient_thinking);
    if (inner.status != RefStatus::kNotFound) {
      if (inner.warning.empty()) inner.thinking_level = th->level;
      return inner;
    }
  }
  if (!lenient_thinking) return {};
  const std::size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) return {};
  auto inner = ResolveReferenceImpl(text.substr(0, colon), models, fuzzy, true);
  if (inner.status == RefStatus::kNotFound) return inner;
  inner.thinking_level.reset();
  inner.warning =
      pike::StrCat({"Invalid thinking level \"", text.substr(colon + 1),
                    "\" in pattern \"", text, "\". Using default instead."});
  return inner;
}

void AddScopedModelUnique(ModelScopeResolution& out, const ModelInfo& m,
                          std::optional<ThinkingLevel> thinking) {
  const std::string key = QualifiedModelKey(m);
  if (std::ranges::any_of(out.scoped_models, [&](const ScopedModel& e) {
        return QualifiedModelKey(e.model) == key;
      })) {
    return;
  }
  out.scoped_models.push_back({.model = m, .thinking_level = thinking});
}

}  // namespace model_types_detail

// ---- ProviderTypes ----

std::string_view ProviderProtocolName(ProviderProtocol protocol) noexcept {
  for (const auto& r : model_types_detail::kProtocols) {
    if (r.protocol == protocol) return r.name;
  }
  return "anthropic_messages";
}

std::optional<ProviderProtocol> ParseProviderProtocol(
    std::string_view value) noexcept {
  for (const auto& r : model_types_detail::kProtocols) {
    if (r.name == value) return r.protocol;
  }
  return std::nullopt;
}

std::string_view ProtocolWireApiName(ProviderProtocol protocol) noexcept {
  for (const auto& r : model_types_detail::kProtocols) {
    if (r.protocol == protocol) return r.wire_api;
  }
  return "openai-completions";
}

std::span<const ProviderPreset> ProviderPresets() noexcept {
  return model_types_detail::kProviderPresets;
}

const ProviderPreset* FindProviderPreset(std::string_view name) noexcept {
  for (const auto& p : model_types_detail::kProviderPresets) {
    if (p.name == name) return &p;
  }
  return nullptr;
}

std::string_view DefaultBaseUrlForProtocol(ProviderProtocol protocol) noexcept {
  for (const auto& p : model_types_detail::kProviderPresets) {
    if (p.protocol == protocol) return p.default_base_url;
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
  const bool ok = std::ranges::all_of(trimmed, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
  });
  if (!ok) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider name '" + std::string{name} +
            "' may contain only letters, digits, '-', '_', and '.'");
  }
  return pike::Ok();
}

pike::Status ValidateEnvVarName(std::string_view name) {
  if (name.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Environment variable name must not be empty");
  }
  auto is_alpha = [](char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
  };
  if (!is_alpha(name.front()) ||
      !std::ranges::all_of(name.substr(1), [&](char c) {
        return is_alpha(c) || (c >= '0' && c <= '9');
      })) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Invalid environment variable name '" + std::string{name} + "'");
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
  if (std::ranges::any_of(trimmed, [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) != 0;
      })) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL must not contain whitespace: '" +
                          std::string{trimmed} + "'");
  }
  std::string scheme;
  std::string_view rest;
  if (model_types_detail::StartsWithIgnoreCase(trimmed, "http://")) {
    scheme = "http://";
    rest = trimmed.substr(7);
  } else if (model_types_detail::StartsWithIgnoreCase(trimmed, "https://")) {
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
  std::string_view host_port = authority;
  if (const auto at = host_port.rfind('@'); at != std::string_view::npos) {
    host_port = host_port.substr(at + 1);
  }
  if (authority.empty() || host_port.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL is missing a host: '" + std::string{trimmed} + "'");
  }
  if (host_port.front() == '[') {
    if (const auto close = host_port.find(']');
        close == std::string_view::npos || close <= 1) {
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
  return ProviderUrlCheck{.normalized_url = std::move(normalized),
                          .is_loopback = is_loopback,
                          .is_insecure_http = is_insecure_http};
}

ProviderProtocol InferDefaultProtocol(
    std::string_view provider_name, std::string_view normalized_url) noexcept {
  if (const auto* preset = FindProviderPreset(provider_name)) {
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
  const std::string_view t = pike::TrimAscii(model_id);
  if (t.empty()) return {};
  if (model_types_detail::StartsWithIgnoreCase(t, "claude-")) {
    return "anthropic";
  }
  if (model_types_detail::StartsWithIgnoreCase(t, "gpt-") ||
      model_types_detail::MatchesShortPrefix(t, "o1") ||
      model_types_detail::MatchesShortPrefix(t, "o3") ||
      model_types_detail::MatchesShortPrefix(t, "o4") ||
      model_types_detail::StartsWithIgnoreCase(t, "codex-")) {
    return "openai";
  }
  if (model_types_detail::StartsWithIgnoreCase(t, "gemini-")) return "gemini";
  return {};
}

std::string_view ProviderAuthSourceName(ProviderAuthSource source) noexcept {
  static constexpr std::array<std::string_view, 6> kNames = {
      "missing", "direct", "env", "stored", "header", "loopback"};
  const auto i = static_cast<std::size_t>(source);
  return i < kNames.size() ? kNames[i] : "missing";
}

bool IsLoopbackUrl(std::string_view url) noexcept {
  const std::string_view t = pike::TrimAscii(url);
  std::string_view rest;
  if (model_types_detail::StartsWithIgnoreCase(t, "http://")) {
    rest = t.substr(7);
  } else if (model_types_detail::StartsWithIgnoreCase(t, "https://")) {
    rest = t.substr(8);
  } else {
    return false;
  }
  const auto auth_end = rest.find_first_of("/?#");
  std::string_view auth =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  if (const auto at = auth.rfind('@'); at != std::string_view::npos) {
    auth = auth.substr(at + 1);
  }
  if (auth.empty()) return false;
  if (auth.front() == '[') {
    const auto close = auth.find(']');
    if (close == std::string_view::npos) return false;
    const std::string_view after = auth.substr(close + 1);
    if (!after.empty() && (after.front() != ':' ||
                           !model_types_detail::IsAllDigits(after.substr(1)))) {
      return false;
    }
    return auth.substr(1, close - 1) == "::1";
  }
  std::string_view host = auth;
  if (const auto colon = auth.find(':'); colon != std::string_view::npos) {
    host = auth.substr(0, colon);
    if (!model_types_detail::IsAllDigits(auth.substr(colon + 1))) return false;
  }
  return ai_detail::EqualsIgnoreCase(host, "localhost") || host == "127.0.0.1";
}

bool HasExplicitAuthHeader(
    const std::map<std::string, std::string>& extra_headers) noexcept {
  for (const auto& [name, value] : extra_headers) {
    if (pike::TrimAscii(value).empty()) continue;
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
  if (!route.protocol) {
    return {
        .source = ProviderAuthSource::kMissing,
        .missing_hint = "Invalid protocol '" + route.protocol_name +
                        "' for provider '" + std::string{provider_name} +
                        "': expected anthropic_messages, openai_responses, "
                        "gemini_generate_content, or openai_chat_completions"};
  }
  auto detect_mode = [&](std::string_view token) noexcept -> RouteAuthMode {
    if (route.auth_mode == RouteAuthMode::kOAuthBearer ||
        IsAnthropicOAuthToken(token)) {
      return RouteAuthMode::kOAuthBearer;
    }
    return RouteAuthMode::kStaticApiKey;
  };
  auto resolve_secret = [](std::string_view raw) -> std::optional<std::string> {
    if (raw.empty()) return std::nullopt;
    if (raw.front() == '!') {
      std::optional<std::string> cached;
      if (pike::config::LookupCachedConfigCommand(raw, cached)) {
        return (cached.has_value() && !cached->empty()) ? cached : std::nullopt;
      }
      // Uncached `!command` values count as configured during synchronous
      // listing without executing shell commands; async request paths warm the
      // cache via `ResolveConfigValueAsync` before transmitting headers.
      return std::string{raw};
    }
    auto resolved = pike::config::ResolveConfigValue(raw);
    return (resolved.has_value() && !resolved->empty()) ? resolved
                                                        : std::nullopt;
  };
  if (!route.api_key.empty()) {
    if (auto resolved = resolve_secret(route.api_key)) {
      const RouteAuthMode mode = detect_mode(*resolved);
      return {.api_key = std::move(*resolved),
              .source = ProviderAuthSource::kDirect,
              .auth_mode = mode,
              .is_subscription = route.is_subscription};
    }
  }
  const ProviderPreset* preset = FindProviderPreset(provider_name);
  const std::string primary_env =
      !route.api_key_env.empty()
          ? route.api_key_env
          : (preset && !preset->primary_api_key_env.empty()
                 ? std::string{preset->primary_api_key_env}
                 : std::string{});
  const bool has_fb = preset && !preset->fallback_api_key_env.empty() &&
                      primary_env == preset->primary_api_key_env;
  if (!primary_env.empty()) {
    if (auto v = model_types_detail::ReadEnvNonEmpty(primary_env.c_str());
        !v.empty()) {
      const RouteAuthMode mode = detect_mode(v);
      return {.api_key = std::move(v),
              .source = ProviderAuthSource::kEnv,
              .auth_mode = mode,
              .is_subscription = route.is_subscription};
    }
    if (has_fb) {
      const std::string fb_name{preset->fallback_api_key_env};
      if (auto v = model_types_detail::ReadEnvNonEmpty(fb_name.c_str());
          !v.empty()) {
        const RouteAuthMode mode = detect_mode(v);
        return {.api_key = std::move(v),
                .source = ProviderAuthSource::kEnv,
                .auth_mode = mode,
                .is_subscription = route.is_subscription};
      }
    }
  }
  if (route.stored_oauth.has_value() &&
      !route.stored_oauth->access_token.empty()) {
    return {.api_key = route.stored_oauth->access_token,
            .source = ProviderAuthSource::kStored,
            .auth_mode = RouteAuthMode::kOAuthBearer,
            .is_subscription =
                route.stored_oauth->is_subscription || route.is_subscription};
  }
  if (!route.stored_api_key.empty()) {
    if (auto resolved = resolve_secret(route.stored_api_key)) {
      const RouteAuthMode mode = detect_mode(*resolved);
      return {.api_key = std::move(*resolved),
              .source = ProviderAuthSource::kStored,
              .auth_mode = mode,
              .is_subscription = route.is_subscription};
    }
  }
  if (HasExplicitAuthHeader(
          pike::config::ResolveConfigHeaders(route.extra_headers))) {
    return {.required = false, .source = ProviderAuthSource::kHeader};
  }
  const std::string_view base = route.base_url.empty()
                                    ? DefaultBaseUrlForProtocol(*route.protocol)
                                    : std::string_view{route.base_url};
  if (route.api_key_env.empty() && IsLoopbackUrl(base)) {
    return {.required = false, .source = ProviderAuthSource::kLoopback};
  }
  std::string hint;
  if (!primary_env.empty()) {
    hint = pike::StrCat(
        {"Missing API key for provider '", provider_name, "': set ",
         primary_env,
         has_fb ? pike::StrCat({" or ", preset->fallback_api_key_env})
                : std::string{},
         " in the environment or store a credential with ",
         "'pike provider login ", provider_name, "'"});
  } else {
    hint = pike::StrCat({"Missing API key for provider '", provider_name,
                         "': configure providers.", provider_name,
                         ".api_key_env in config.json or store a credential ",
                         "with 'pike provider login ", provider_name, "'"});
  }
  return {.source = ProviderAuthSource::kMissing,
          .missing_hint = std::move(hint)};
}

// ---- ModelResolver ----

CliModelResolution ResolveCliModel(
    std::string_view pattern, std::span<const ModelInfo> models,
    std::optional<ThinkingLevel> explicit_thinking) {
  namespace md = model_types_detail;
  CliModelResolution out;
  const std::string_view trimmed = pike::TrimAscii(pattern);
  if (trimmed.empty()) return out;
  if (models.empty()) {
    out.error =
        "No models available. Check your local model gateway configuration.";
    return out;
  }
  const auto matched = md::ResolveReferenceImpl(trimmed, models, true, false);
  if (matched.status == md::RefStatus::kResolved &&
      !matched.candidates.empty()) {
    out.model = *matched.candidates.front();
    out.thinking_level =
        explicit_thinking ? explicit_thinking : matched.thinking_level;
    out.warning = matched.warning;
    return out;
  }
  if (matched.status == md::RefStatus::kAmbiguous) {
    std::vector<std::string> names;
    for (const auto* m : matched.candidates) {
      names.push_back(md::QualifiedModelKey(*m));
    }
    std::ranges::sort(names);
    std::string joined;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i > 0) joined += ", ";
      joined += names[i];
    }
    out.error = pike::StrCat({"Model \"", trimmed,
                              "\" is ambiguous across providers: ", joined,
                              ". Use provider/model."});
    return out;
  }
  out.error = pike::StrCat(
      {"Model \"", trimmed,
       "\" not found. Use 'pike --list-models' to see available models."});
  return out;
}

ModelScopeResolution ResolveModelScope(std::span<const std::string> patterns,
                                       std::span<const ModelInfo> models) {
  namespace md = model_types_detail;
  ModelScopeResolution out;
  for (const auto& raw : patterns) {
    const std::string_view pat = pike::TrimAscii(raw);
    if (pat.empty()) continue;
    if (pat.find_first_of("*?[") != std::string_view::npos) {
      const auto th = md::SplitThinkingSuffix(pat);
      const std::string_view glob = th ? th->base : pat;
      const auto lvl =
          th ? std::optional<ThinkingLevel>{th->level} : std::nullopt;
      const auto exact = md::MatchDirectReference(glob, models, false);
      std::vector<const ModelInfo*> matches;
      if (exact.status != md::RefStatus::kNotFound) {
        matches = exact.candidates;
      } else {
        const std::string lg = pike::ToLowerAscii(glob);
        for (const auto& m : models) {
          if (md::GlobMatchImpl(
                  lg, 0, pike::ToLowerAscii(md::QualifiedModelKey(m)), 0) ||
              md::GlobMatchImpl(lg, 0, pike::ToLowerAscii(m.id), 0)) {
            matches.push_back(&m);
          }
        }
      }
      if (matches.empty()) {
        out.warnings.push_back(
            pike::StrCat({"No models match pattern \"", pat, "\""}));
      }
      for (const auto* m : matches) md::AddScopedModelUnique(out, *m, lvl);
      continue;
    }

    const auto matched = md::ResolveReferenceImpl(pat, models, true, true);
    if (matched.status == md::RefStatus::kNotFound) {
      out.warnings.push_back(
          pike::StrCat({"No models match pattern \"", pat, "\""}));
      continue;
    }
    if (!matched.warning.empty()) out.warnings.push_back(matched.warning);
    if (matched.status == md::RefStatus::kAmbiguous) {
      std::set<std::string> provs;
      for (const auto* m : matched.candidates) provs.insert(m->provider);
      std::string joined;
      for (const auto& p : provs) {
        if (!joined.empty()) joined += ", ";
        joined += p;
      }
      out.warnings.push_back(pike::StrCat(
          {"Pattern \"", pat, "\" matches several providers: ", joined,
           ". Use provider/id to choose one."}));
    }
    for (const auto* m : matched.candidates) {
      md::AddScopedModelUnique(out, *m, matched.thinking_level);
    }
  }
  return out;
}

std::vector<ModelInfo> FuzzyFilterModels(std::span<const ModelInfo> models,
                                         std::string_view search_query) {
  const std::string q = pike::ToLowerAscii(pike::TrimAscii(search_query));
  std::vector<ModelInfo> out;
  for (const auto& m : models) {
    if (q.empty()) {
      out.push_back(m);
      continue;
    }
    const std::string h = pike::ToLowerAscii(
        m.provider.empty() ? m.id : (m.provider + " " + m.id));
    bool ok = true;
    for (std::size_t s = 0; s < q.size() && ok;) {
      while (s < q.size() && q[s] == ' ') ++s;
      if (s >= q.size()) break;
      const std::size_t e = std::min(q.size(), q.find(' ', s));
      std::size_t hi = 0;
      for (std::size_t j = s; j < e; ++j) {
        const std::size_t f = h.find(q[j], hi);
        if (f == std::string::npos) {
          ok = false;
          break;
        }
        hi = f + 1;
      }
      s = e;
    }
    if (ok) out.push_back(m);
  }
  return out;
}

std::vector<ThinkingLevel> AvailableThinkingLevels(
    const std::optional<ModelInfo>& model) {
  std::vector<ThinkingLevel> out{ThinkingLevel::kOff};
  const auto all = ThinkingLevelsUpTo(ThinkingLevel::kMax);
  if (!model) {
    out.insert(out.end(), all.begin(), all.end());
    return out;
  }
  if (!model->SupportsReasoning()) return out;
  for (const auto lvl : all) {
    if (std::ranges::contains(model->reasoning_levels, lvl)) out.push_back(lvl);
  }
  return out;
}

std::string FormatTokenCount(std::int64_t count) {
  if (count <= 0) return "—";
  auto fmt = [&](std::int64_t unit, const char* suf) {
    return (count % unit == 0)
               ? (std::to_string(count / unit) + suf)
               : (pike::FormatFixed1(static_cast<double>(count) /
                                     static_cast<double>(unit)) +
                  suf);
  };
  if (count >= 1'000'000) return fmt(1'000'000, "M");
  if (count >= 1'000) return fmt(1'000, "K");
  return std::to_string(count);
}

}  // namespace pike::ai
