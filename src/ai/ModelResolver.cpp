#include "pike/ai/ModelResolver.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <format>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {
namespace {

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view TrimAscii(std::string_view s) {
  const std::size_t begin = s.find_first_not_of(" \t\r\n");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = s.find_last_not_of(" \t\r\n");
  return s.substr(begin, end - begin + 1);
}

// Strict pi thinking-level vocabulary for `:<thinking>` suffixes (only
// canonical spellings so ids like `:min` or `:none` stay literal unless
// canonical).
std::optional<ThinkingLevel> ParseCanonicalThinkingSuffix(std::string_view s) {
  if (s == "off") return ThinkingLevel::kOff;
  if (s == "minimal") return ThinkingLevel::kMinimal;
  if (s == "low") return ThinkingLevel::kLow;
  if (s == "medium") return ThinkingLevel::kMedium;
  if (s == "high") return ThinkingLevel::kHigh;
  if (s == "xhigh") return ThinkingLevel::kXHigh;
  if (s == "max") return ThinkingLevel::kMax;
  return std::nullopt;
}

struct SplitThinking {
  std::string_view base;
  ThinkingLevel level;
};

std::optional<SplitThinking> SplitThinkingSuffix(std::string_view text) {
  const std::size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view suffix = text.substr(colon + 1);
  const auto parsed = ParseCanonicalThinkingSuffix(suffix);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  return SplitThinking{.base = text.substr(0, colon), .level = *parsed};
}

bool IsDatedModelId(std::string_view id) {
  if (id.size() < 9 || id[id.size() - 9] != '-') {
    return false;
  }
  for (std::size_t i = id.size() - 8; i < id.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(id[i]))) {
      return false;
    }
  }
  return true;
}

bool IsAliasModelId(std::string_view id) {
  return id.ends_with("-latest") || !IsDatedModelId(id);
}

const ModelInfo* BestFuzzyMatch(const std::vector<const ModelInfo*>& matches) {
  if (matches.empty()) {
    return nullptr;
  }
  std::vector<const ModelInfo*> pool;
  for (const ModelInfo* m : matches) {
    if (IsAliasModelId(m->id)) {
      pool.push_back(m);
    }
  }
  if (pool.empty()) {
    pool = matches;
  }
  std::sort(
      pool.begin(), pool.end(),
      [](const ModelInfo* a, const ModelInfo* b) { return a->id > b->id; });
  return pool.front();
}

struct SplitProvider {
  std::string provider;
  std::string model_text;
};

std::optional<SplitProvider> SplitProviderPrefix(
    std::string_view text, std::span<const ModelInfo> models) {
  const std::string lower_text = ToLowerAscii(text);
  std::optional<SplitProvider> best;
  for (const ModelInfo& m : models) {
    if (m.provider.empty()) {
      continue;
    }
    const std::string prefix = ToLowerAscii(TrimAscii(m.provider));
    if (prefix.empty() ||
        (best.has_value() && best->provider.size() >= m.provider.size())) {
      continue;
    }
    const std::size_t slash = lower_text.find('/', prefix.size());
    if (slash == std::string::npos ||
        TrimAscii(std::string_view{lower_text}.substr(0, slash)) != prefix) {
      continue;
    }
    const std::string_view rest = TrimAscii(text.substr(slash + 1));
    if (!rest.empty()) {
      best = SplitProvider{.provider = m.provider,
                           .model_text = std::string{rest}};
    }
  }
  return best;
}

std::vector<const ModelInfo*> FuzzySubstringMatches(
    std::string_view text, std::span<const ModelInfo> models) {
  const std::string needle = ToLowerAscii(text);
  std::vector<const ModelInfo*> out;
  for (const ModelInfo& m : models) {
    if (ToLowerAscii(m.id).find(needle) != std::string::npos ||
        (!m.name.empty() &&
         ToLowerAscii(m.name).find(needle) != std::string::npos)) {
      out.push_back(&m);
    }
  }
  return out;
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
      matched = matched || (tc == spec[idx]);
      ++idx;
    }
  }
  return negate ? !matched : matched;
}

// Simple case-insensitive glob matcher supporting `*`, `?`, and `[abc]`.
bool GlobMatchImpl(std::string_view pattern, std::size_t pi,
                   std::string_view text, std::size_t ti) {
  while (pi < pattern.size()) {
    const char pc = pattern[pi];
    if (pc == '*') {
      while (pi < pattern.size() && pattern[pi] == '*') {
        ++pi;
      }
      if (pi == pattern.size()) {
        return true;
      }
      for (std::size_t k = ti; k <= text.size(); ++k) {
        if (GlobMatchImpl(pattern, pi, text, k)) {
          return true;
        }
      }
      return false;
    }
    if (ti >= text.size()) {
      return false;
    }
    if (pc == '?') {
      ++pi;
      ++ti;
      continue;
    }
    if (pc == '[') {
      if (const std::size_t close = pattern.find(']', pi + 1);
          close != std::string_view::npos) {
        if (!MatchBracketClass(pattern.substr(pi + 1, close - pi - 1),
                               text[ti])) {
          return false;
        }
        pi = close + 1;
        ++ti;
        continue;
      }
    }
    if (pc != text[ti]) {
      return false;
    }
    ++pi;
    ++ti;
  }
  return ti == text.size();
}

bool GlobMatchNoCase(std::string_view text, std::string_view pattern) {
  const std::string lt = ToLowerAscii(text);
  const std::string lp = ToLowerAscii(pattern);
  return GlobMatchImpl(lp, 0, lt, 0);
}

enum class RefStatus {
  kResolved,
  kAmbiguous,
  kNotFound,
};

struct RefMatch {
  RefStatus status{RefStatus::kNotFound};
  std::vector<const ModelInfo*> candidates{};
  std::optional<ThinkingLevel> thinking_level{};
  std::string warning{};
};

const ModelInfo* MatchWithinProvider(const SplitProvider& split,
                                     std::span<const ModelInfo> models,
                                     const std::vector<const ModelInfo*>& raw,
                                     bool fuzzy) {
  std::vector<const ModelInfo*> provider_models;
  for (const ModelInfo& m : models) {
    if (m.provider == split.provider) {
      provider_models.push_back(&m);
    }
  }
  const std::string lower_model_text = ToLowerAscii(split.model_text);
  for (const ModelInfo* m : provider_models) {
    if (ToLowerAscii(m->id) == lower_model_text) {
      return m;
    }
  }
  for (const ModelInfo* m : raw) {
    if (m->provider == split.provider) {
      return m;
    }
  }
  if (!fuzzy) {
    return nullptr;
  }
  std::vector<const ModelInfo*> sub;
  for (const ModelInfo* m : provider_models) {
    if (ToLowerAscii(m->id).find(lower_model_text) != std::string::npos ||
        (!m->name.empty() &&
         ToLowerAscii(m->name).find(lower_model_text) != std::string::npos)) {
      sub.push_back(m);
    }
  }
  return BestFuzzyMatch(sub);
}

RefMatch MatchDirectReference(std::string_view text,
                              std::span<const ModelInfo> models, bool fuzzy) {
  const std::string lower_text = ToLowerAscii(text);
  std::vector<const ModelInfo*> raw;
  for (const ModelInfo& m : models) {
    if (ToLowerAscii(m.id) == lower_text) {
      raw.push_back(&m);
    }
  }

  if (const auto split = SplitProviderPrefix(text, models); split.has_value()) {
    if (const ModelInfo* named =
            MatchWithinProvider(*split, models, raw, fuzzy);
        named != nullptr) {
      return RefMatch{.status = RefStatus::kResolved, .candidates = {named}};
    }
  }

  if (!raw.empty()) {
    std::set<std::string> providers;
    for (const ModelInfo* m : raw) {
      providers.insert(m->provider);
    }
    if (providers.size() <= 1) {
      return RefMatch{.status = RefStatus::kResolved,
                      .candidates = {raw.front()}};
    }
    return RefMatch{.status = RefStatus::kAmbiguous, .candidates = raw};
  }
  return RefMatch{.status = RefStatus::kNotFound};
}

RefMatch ResolveReferenceImpl(std::string_view text,
                              std::span<const ModelInfo> models, bool fuzzy,
                              bool lenient_thinking) {
  RefMatch direct = MatchDirectReference(text, models, fuzzy);
  if (direct.status != RefStatus::kNotFound) {
    return direct;
  }

  if (fuzzy) {
    const auto matches = FuzzySubstringMatches(text, models);
    if (const ModelInfo* best = BestFuzzyMatch(matches); best != nullptr) {
      std::vector<const ModelInfo*> tied;
      std::set<std::string> providers;
      for (const ModelInfo* m : matches) {
        if (m->id == best->id) {
          tied.push_back(m);
          providers.insert(m->provider);
        }
      }
      if (providers.size() <= 1) {
        return RefMatch{.status = RefStatus::kResolved, .candidates = {best}};
      }
      return RefMatch{.status = RefStatus::kAmbiguous, .candidates = tied};
    }
  }

  if (const auto thinking = SplitThinkingSuffix(text); thinking.has_value()) {
    RefMatch inner =
        ResolveReferenceImpl(thinking->base, models, fuzzy, lenient_thinking);
    if (inner.status != RefStatus::kNotFound) {
      if (inner.warning.empty()) {
        inner.thinking_level = thinking->level;
      }
      return inner;
    }
  }

  if (!lenient_thinking) {
    return RefMatch{.status = RefStatus::kNotFound};
  }

  const std::size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) {
    return RefMatch{.status = RefStatus::kNotFound};
  }
  const std::string_view suffix = text.substr(colon + 1);
  RefMatch inner = ResolveReferenceImpl(text.substr(0, colon), models, fuzzy,
                                        lenient_thinking);
  if (inner.status == RefStatus::kNotFound) {
    return inner;
  }
  inner.thinking_level.reset();
  inner.warning = std::format(
      "Invalid thinking level \"{}\" in pattern \"{}\". Using default instead.",
      suffix, text);
  return inner;
}

std::string QualifiedModelKey(const ModelInfo& m) {
  if (m.provider.empty()) {
    return m.id;
  }
  return m.provider + "/" + m.id;
}

bool FuzzySubsequenceMatches(std::string_view haystack,
                             std::string_view query) {
  if (query.empty()) {
    return true;
  }
  const std::string h = ToLowerAscii(haystack);
  const std::string q = ToLowerAscii(query);
  // Multi-token search (space-separated tokens all match as subsequences).
  std::size_t start = 0;
  while (start < q.size()) {
    while (start < q.size() && q[start] == ' ') {
      ++start;
    }
    if (start >= q.size()) {
      break;
    }
    std::size_t end = q.find(' ', start);
    if (end == std::string::npos) {
      end = q.size();
    }
    const std::string_view token =
        std::string_view{q}.substr(start, end - start);
    std::size_t hi = 0;
    for (const char tc : token) {
      const std::size_t found = h.find(tc, hi);
      if (found == std::string::npos) {
        return false;
      }
      hi = found + 1;
    }
    start = end;
  }
  return true;
}

}  // namespace

CliModelResolution ResolveCliModel(
    std::string_view pattern, std::span<const ModelInfo> models,
    std::optional<ThinkingLevel> explicit_thinking) {
  CliModelResolution out;
  const std::string_view trimmed = TrimAscii(pattern);
  if (trimmed.empty()) {
    return out;
  }
  if (models.empty()) {
    out.error =
        "No models available. Check your local model gateway configuration.";
    return out;
  }

  const RefMatch matched = ResolveReferenceImpl(trimmed, models, /*fuzzy=*/true,
                                                /*lenient_thinking=*/false);
  if (matched.status == RefStatus::kResolved && !matched.candidates.empty()) {
    out.model = *matched.candidates.front();
    out.thinking_level = explicit_thinking.has_value() ? explicit_thinking
                                                       : matched.thinking_level;
    out.warning = matched.warning;
    return out;
  }
  if (matched.status == RefStatus::kAmbiguous) {
    std::vector<std::string> names;
    names.reserve(matched.candidates.size());
    for (const ModelInfo* m : matched.candidates) {
      names.push_back(QualifiedModelKey(*m));
    }
    std::sort(names.begin(), names.end());
    std::string joined;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (i > 0) joined += ", ";
      joined += names[i];
    }
    out.error = std::format(
        "Model \"{}\" is ambiguous across providers: {}. Use provider/model.",
        trimmed, joined);
    return out;
  }

  out.error = std::format(
      "Model \"{}\" not found. Use --list-models to see available models.",
      trimmed);
  return out;
}

namespace {

void AddScopedModelUnique(ModelScopeResolution& out, const ModelInfo& m,
                          std::optional<ThinkingLevel> thinking) {
  const std::string key = QualifiedModelKey(m);
  for (const ScopedModel& existing : out.scoped_models) {
    if (QualifiedModelKey(existing.model) == key) {
      return;
    }
  }
  out.scoped_models.push_back(
      ScopedModel{.model = m, .thinking_level = thinking});
}

void ResolveGlobScopePattern(std::string_view pattern,
                             std::span<const ModelInfo> models,
                             ModelScopeResolution& out) {
  const auto thinking = SplitThinkingSuffix(pattern);
  const std::string_view glob = thinking.has_value() ? thinking->base : pattern;
  const std::optional<ThinkingLevel> level =
      thinking.has_value() ? std::optional<ThinkingLevel>{thinking->level}
                           : std::nullopt;
  const RefMatch exact = MatchDirectReference(glob, models, /*fuzzy=*/false);
  std::vector<const ModelInfo*> matches;
  if (exact.status == RefStatus::kResolved ||
      exact.status == RefStatus::kAmbiguous) {
    matches = exact.candidates;
  } else {
    for (const ModelInfo& m : models) {
      if (GlobMatchNoCase(QualifiedModelKey(m), glob) ||
          GlobMatchNoCase(m.id, glob)) {
        matches.push_back(&m);
      }
    }
  }
  if (matches.empty()) {
    out.warnings.push_back(
        std::format("No models match pattern \"{}\"", pattern));
  }
  for (const ModelInfo* m : matches) {
    AddScopedModelUnique(out, *m, level);
  }
}

}  // namespace

ModelScopeResolution ResolveModelScope(std::span<const std::string> patterns,
                                       std::span<const ModelInfo> models) {
  ModelScopeResolution out;
  for (const std::string& raw_pattern : patterns) {
    const std::string_view pattern = TrimAscii(raw_pattern);
    if (pattern.empty()) {
      continue;
    }
    const bool has_glob = pattern.find('*') != std::string_view::npos ||
                          pattern.find('?') != std::string_view::npos ||
                          pattern.find('[') != std::string_view::npos;
    if (has_glob) {
      ResolveGlobScopePattern(pattern, models, out);
      continue;
    }

    const RefMatch matched = ResolveReferenceImpl(
        pattern, models, /*fuzzy=*/true, /*lenient_thinking=*/true);
    if (matched.status == RefStatus::kNotFound) {
      out.warnings.push_back(
          std::format("No models match pattern \"{}\"", pattern));
      continue;
    }
    if (!matched.warning.empty()) {
      out.warnings.push_back(matched.warning);
    }
    if (matched.status == RefStatus::kAmbiguous) {
      std::set<std::string> providers;
      for (const ModelInfo* m : matched.candidates) {
        providers.insert(m->provider);
      }
      std::string joined;
      for (const std::string& p : providers) {
        if (!joined.empty()) joined += ", ";
        joined += p;
      }
      out.warnings.push_back(std::format(
          "Pattern \"{}\" matches several providers: {}. Use provider/id to "
          "choose one.",
          pattern, joined));
    }
    for (const ModelInfo* m : matched.candidates) {
      AddScopedModelUnique(out, *m, matched.thinking_level);
    }
  }

  return out;
}

std::vector<ModelInfo> FuzzyFilterModels(std::span<const ModelInfo> models,
                                         std::string_view search_query) {
  std::vector<ModelInfo> out;
  const std::string_view query = TrimAscii(search_query);
  for (const ModelInfo& m : models) {
    const std::string hay =
        m.provider.empty() ? m.id : (m.provider + " " + m.id);
    if (FuzzySubsequenceMatches(hay, query)) {
      out.push_back(m);
    }
  }
  return out;
}

std::vector<ThinkingLevel> AvailableThinkingLevels(
    const std::optional<ModelInfo>& model) {
  static constexpr ThinkingLevel kAllLevels[] = {
      ThinkingLevel::kOff,    ThinkingLevel::kMinimal, ThinkingLevel::kLow,
      ThinkingLevel::kMedium, ThinkingLevel::kHigh,    ThinkingLevel::kXHigh,
      ThinkingLevel::kMax,
  };
  if (!model.has_value()) {
    return std::vector<ThinkingLevel>(std::begin(kAllLevels),
                                      std::end(kAllLevels));
  }
  if (!model->SupportsReasoning()) {
    return {ThinkingLevel::kOff};
  }
  std::vector<ThinkingLevel> out{ThinkingLevel::kOff};
  if (!model->reasoning_levels.empty()) {
    for (const ThinkingLevel lvl : kAllLevels) {
      if (lvl == ThinkingLevel::kOff) {
        continue;
      }
      if (std::find(model->reasoning_levels.begin(),
                    model->reasoning_levels.end(),
                    lvl) != model->reasoning_levels.end()) {
        out.push_back(lvl);
      }
    }
  } else {
    for (const ThinkingLevel lvl : kAllLevels) {
      if (lvl == ThinkingLevel::kOff) {
        continue;
      }
      if (static_cast<std::uint8_t>(lvl) <=
          static_cast<std::uint8_t>(model->thinking.max_level)) {
        out.push_back(lvl);
      }
    }
  }
  return out;
}

std::string FormatTokenCount(std::int64_t count) {
  if (count >= 1'000'000) {
    if (count % 1'000'000 == 0) {
      return std::format("{}M", count / 1'000'000);
    }
    return std::format("{:.1f}M", static_cast<double>(count) / 1'000'000.0);
  }
  if (count >= 1'000) {
    if (count % 1'000 == 0) {
      return std::format("{}K", count / 1'000);
    }
    return std::format("{:.1f}K", static_cast<double>(count) / 1'000.0);
  }
  return std::to_string(count);
}

}  // namespace pike::ai
