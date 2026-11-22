#include "ToolSearchRanker.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

bool IsStopWord(std::string_view w) noexcept {
  static constexpr std::string_view kStopWords[] = {
      "a",  "an",  "and",  "are", "as",   "at", "be",
      "by", "for", "from", "in",  "is",   "it", "of",
      "on", "or",  "that", "the", "this", "to", "with",
  };
  for (const std::string_view s : kStopWords) {
    if (w == s) {
      return true;
    }
  }
  return false;
}

bool IsAsciiAlphaNum(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

bool IsAllAsciiLowerNum(std::string_view w) noexcept {
  for (const char ch : w) {
    const auto c = static_cast<unsigned char>(ch);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
      return false;
    }
  }
  return !w.empty();
}

std::string Stem(std::string term) {
  if (term.size() > 4 && term.ends_with("ies")) {
    term.resize(term.size() - 3);
    term.push_back('y');
    return term;
  }
  if (term.size() > 4 && (term.ends_with("ches") || term.ends_with("shes") ||
                          term.ends_with("sses") || term.ends_with("xes") ||
                          term.ends_with("zes"))) {
    term.resize(term.size() - 2);
    return term;
  }
  if (term.size() > 3 && term.ends_with("s") && !term.ends_with("ss")) {
    term.pop_back();
    return term;
  }
  return term;
}

std::string NormalizeExactName(std::string_view name) {
  std::size_t begin = 0;
  std::size_t end = name.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(name[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(name[end - 1])) != 0) {
    --end;
  }
  std::string out;
  out.reserve(end - begin);
  for (std::size_t i = begin; i < end; ++i) {
    const auto c = static_cast<unsigned char>(name[i]);
    if (c >= 'A' && c <= 'Z') {
      out.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '$') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('_');
    }
  }
  return out;
}

bool IsExactNameQuery(std::string_view normalized_query,
                      std::string_view tool_name) {
  if (normalized_query.empty()) {
    return false;
  }
  const std::string normalized = NormalizeExactName(tool_name);
  if (normalized == normalized_query) {
    return true;
  }
  const std::string suffix = "__" + std::string{normalized_query};
  return normalized.ends_with(suffix);
}

const glz::generic* ResolveLocalRef(std::string_view ref,
                                    const glz::generic& root) {
  if (!ref.starts_with("#/")) {
    return nullptr;
  }
  const glz::generic* current = &root;
  std::size_t pos = 2;
  while (pos <= ref.size()) {
    const std::size_t slash = ref.find('/', pos);
    const std::string_view raw_seg = slash == std::string_view::npos
                                         ? ref.substr(pos)
                                         : ref.substr(pos, slash - pos);
    std::string key;
    key.reserve(raw_seg.size());
    for (std::size_t i = 0; i < raw_seg.size(); ++i) {
      if (raw_seg[i] == '~' && i + 1 < raw_seg.size()) {
        if (raw_seg[i + 1] == '1') {
          key.push_back('/');
          ++i;
          continue;
        }
        if (raw_seg[i + 1] == '0') {
          key.push_back('~');
          ++i;
          continue;
        }
      }
      key.push_back(raw_seg[i]);
    }
    if (!current->is_object()) {
      return nullptr;
    }
    const auto& obj = current->get_object();
    const auto it = obj.find(key);
    if (it == obj.end()) {
      return nullptr;
    }
    current = &it->second;
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1;
  }
  return current;
}

void CollectSchemaText(const glz::generic& schema, const glz::generic& root,
                       std::vector<std::string>& parts,
                       std::unordered_set<const glz::generic*>& seen) {
  if (!schema.is_object()) {
    return;
  }
  const auto& obj = schema.get_object();
  if (const auto it = obj.find("$ref");
      it != obj.end() && it->second.is_string()) {
    if (const glz::generic* target =
            ResolveLocalRef(it->second.get_string(), root);
        target != nullptr && seen.insert(target).second) {
      CollectSchemaText(*target, root, parts, seen);
    }
  }
  if (const auto it = obj.find("description");
      it != obj.end() && it->second.is_string()) {
    parts.push_back(it->second.get_string());
  }
  if (const auto it = obj.find("properties");
      it != obj.end() && it->second.is_object()) {
    for (const auto& [prop_name, prop_schema] : it->second.get_object()) {
      parts.push_back(prop_name);
      CollectSchemaText(prop_schema, root, parts, seen);
    }
  }
  if (const auto it = obj.find("items"); it != obj.end()) {
    CollectSchemaText(it->second, root, parts, seen);
  }
  for (const std::string_view key : {"anyOf", "oneOf", "allOf"}) {
    if (const auto it = obj.find(std::string{key});
        it != obj.end() && it->second.is_array()) {
      for (const glz::generic& variant : it->second.get_array()) {
        CollectSchemaText(variant, root, parts, seen);
      }
    }
  }
}

struct IndexedDoc {
  std::string name{};
  std::size_t original_index{0};
  std::unordered_set<std::string> name_terms{};
  std::vector<std::string> local_name_terms{};
  std::unordered_map<std::string, std::size_t> text_counts{};
  std::size_t text_length{0};
  std::unordered_set<std::string> namespace_terms{};
};

IndexedDoc IndexDocument(const ToolSearchDocument& doc,
                         std::size_t original_index) {
  IndexedDoc idx;
  idx.name = doc.name;
  idx.original_index = original_index;
  for (std::string& term : TokenizeToolSearch(doc.text)) {
    ++idx.text_counts[std::move(term)];
    ++idx.text_length;
  }
  for (std::string& term : TokenizeToolSearch(doc.name)) {
    idx.name_terms.insert(std::move(term));
  }
  const std::size_t sep = doc.name.rfind("__");
  const std::string_view local =
      sep == std::string::npos ? std::string_view{doc.name}
                               : std::string_view{doc.name}.substr(sep + 2);
  std::unordered_set<std::string> seen_local;
  for (std::string& term : TokenizeToolSearch(local)) {
    if (seen_local.insert(term).second) {
      idx.local_name_terms.push_back(std::move(term));
    }
  }
  for (std::string& term : TokenizeToolSearch(doc.namespace_text)) {
    idx.namespace_terms.insert(std::move(term));
  }
  return idx;
}

std::string NormalizeSearchText(std::string_view text) {
  std::string spaced;
  spaced.reserve(text.size() + 16);
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto c = static_cast<unsigned char>(text[i]);
    if (i > 0) {
      const auto prev = static_cast<unsigned char>(text[i - 1]);
      const bool prev_lower_or_digit =
          (prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9');
      const bool curr_upper = (c >= 'A' && c <= 'Z');
      if (prev_lower_or_digit && curr_upper) {
        spaced.push_back(' ');
      } else if (curr_upper && i + 1 < text.size()) {
        const auto next = static_cast<unsigned char>(text[i + 1]);
        const bool prev_upper = (prev >= 'A' && prev <= 'Z');
        const bool next_lower = (next >= 'a' && next <= 'z');
        if (prev_upper && next_lower) {
          spaced.push_back(' ');
        }
      }
    }
    if (IsAsciiAlphaNum(c)) {
      spaced.push_back(static_cast<char>(
          (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : static_cast<int>(c)));
    } else if (c >= 0x80) {
      // Preserve UTF-8 non-ASCII letters/characters as token characters.
      spaced.push_back(static_cast<char>(c));
    } else {
      spaced.push_back(' ');
    }
  }
  return spaced;
}

struct ScoredMatch {
  std::string name{};
  double score{0.0};
  std::size_t covered{0};
  bool exact{false};
  std::size_t original_index{0};
};

std::unordered_map<std::string, double> ComputeTermIdf(
    const std::vector<std::string>& query_terms,
    const std::vector<IndexedDoc>& indexed, double& full_name_bonus) {
  std::unordered_map<std::string, double> idf;
  const double n_docs = static_cast<double>(indexed.size());
  for (const std::string& term : query_terms) {
    std::size_t freq = 0;
    for (const IndexedDoc& doc : indexed) {
      if (doc.name_terms.contains(term) || doc.text_counts.contains(term) ||
          doc.namespace_terms.contains(term)) {
        ++freq;
      }
    }
    const double df = static_cast<double>(freq);
    const double value = std::log(1.0 + (n_docs - df + 0.5) / (df + 0.5));
    idf.emplace(term, value);
    full_name_bonus += value;
  }
  return idf;
}

std::optional<ScoredMatch> ScoreIndexedDocument(
    const IndexedDoc& doc, const std::vector<std::string>& query_terms,
    const std::unordered_set<std::string>& query_set,
    const std::unordered_map<std::string, double>& idf,
    const std::string& exact_query, double avg_len, double full_name_bonus,
    double k1, double b) {
  constexpr double kNameWeight = 3.0;
  constexpr double kNamespaceWeight = 0.5;
  const double norm =
      k1 * (1.0 - b + (b * static_cast<double>(doc.text_length)) / avg_len);
  double score = 0.0;
  std::size_t covered = 0;
  for (const std::string& term : query_terms) {
    const auto it = doc.text_counts.find(term);
    const double count =
        it == doc.text_counts.end() ? 0.0 : static_cast<double>(it->second);
    const double weight =
        (doc.name_terms.contains(term) ? kNameWeight : 0.0) +
        (doc.namespace_terms.contains(term) ? kNamespaceWeight : 0.0) +
        (count > 0.0 ? (count * (k1 + 1.0)) / (count + norm) : 0.0);
    if (weight > 0.0) {
      ++covered;
    }
    score += idf.at(term) * weight;
  }
  if (score == 0.0) {
    return std::nullopt;
  }
  if (!doc.local_name_terms.empty()) {
    const bool all_local = std::all_of(
        doc.local_name_terms.begin(), doc.local_name_terms.end(),
        [&](const std::string& t) { return query_set.contains(t); });
    if (all_local) {
      score += full_name_bonus;
    }
  }
  return ScoredMatch{
      .name = doc.name,
      .score = score,
      .covered = covered,
      .exact = IsExactNameQuery(exact_query, doc.name),
      .original_index = doc.original_index,
  };
}

}  // namespace

std::vector<std::string> TokenizeToolSearch(std::string_view text) {
  const std::string spaced = NormalizeSearchText(text);
  std::vector<std::string> tokens;
  std::size_t pos = 0;
  while (pos < spaced.size()) {
    while (pos < spaced.size() && spaced[pos] == ' ') {
      ++pos;
    }
    if (pos >= spaced.size()) {
      break;
    }
    const std::size_t end = spaced.find(' ', pos);
    std::string word = end == std::string::npos ? spaced.substr(pos)
                                                : spaced.substr(pos, end - pos);
    pos = end == std::string::npos ? spaced.size() : end + 1;
    if (word.empty() || IsStopWord(word)) {
      continue;
    }
    if (IsAllAsciiLowerNum(word)) {
      word = Stem(std::move(word));
    }
    if (!word.empty() && !IsStopWord(word)) {
      tokens.push_back(std::move(word));
    }
  }
  return tokens;
}

ToolSearchDocument CreateToolSearchDocument(
    std::string_view name, std::string_view description,
    std::string_view parameters_json, std::string_view namespace_name,
    std::string_view namespace_description,
    std::string_view namespace_instructions) {
  std::vector<std::string> parts;
  if (!description.empty()) {
    parts.emplace_back(description);
  }
  if (!parameters_json.empty()) {
    glz::generic root{};
    if (!glz::read<glz::opts{.error_on_unknown_keys = false}>(
            root, parameters_json)) {
      std::unordered_set<const glz::generic*> seen{&root};
      CollectSchemaText(root, root, parts, seen);
    }
  }
  std::string text;
  for (const std::string& p : parts) {
    bool has_non_space = false;
    for (const char c : p) {
      if (std::isspace(static_cast<unsigned char>(c)) == 0) {
        has_non_space = true;
        break;
      }
    }
    if (!has_non_space) {
      continue;
    }
    if (!text.empty()) {
      text.push_back(' ');
    }
    text += p;
  }

  std::string ns_text;
  auto append_ns = [&](std::string_view piece) {
    if (piece.empty()) {
      return;
    }
    if (!ns_text.empty()) {
      ns_text.push_back(' ');
    }
    ns_text.append(piece.data(), piece.size());
  };
  append_ns(namespace_name);
  append_ns(namespace_description);
  append_ns(namespace_instructions);

  return ToolSearchDocument{
      .name = std::string{name},
      .text = std::move(text),
      .namespace_text = std::move(ns_text),
  };
}

std::vector<ToolSearchMatch> RankToolSearch(
    std::string_view query, const std::vector<ToolSearchDocument>& documents,
    std::size_t limit, double k1, double b) {
  const std::vector<std::string> raw_query_terms = TokenizeToolSearch(query);
  std::vector<std::string> query_terms;
  std::unordered_set<std::string> query_set;
  for (const std::string& term : raw_query_terms) {
    if (query_set.insert(term).second) {
      query_terms.push_back(term);
    }
  }
  if (query_terms.empty() || documents.empty() || limit == 0) {
    return {};
  }

  std::vector<IndexedDoc> indexed;
  indexed.reserve(documents.size());
  double total_length = 0.0;
  for (std::size_t i = 0; i < documents.size(); ++i) {
    indexed.push_back(IndexDocument(documents[i], i));
    total_length += static_cast<double>(indexed.back().text_length);
  }
  const double avg_len =
      total_length > 0.0 ? total_length / static_cast<double>(indexed.size())
                         : 1.0;

  double full_name_bonus = 0.0;
  const std::unordered_map<std::string, double> idf =
      ComputeTermIdf(query_terms, indexed, full_name_bonus);
  const std::string exact_query = NormalizeExactName(query);

  std::vector<ScoredMatch> matches;
  for (const IndexedDoc& doc : indexed) {
    if (auto scored =
            ScoreIndexedDocument(doc, query_terms, query_set, idf, exact_query,
                                 avg_len, full_name_bonus, k1, b);
        scored.has_value()) {
      matches.push_back(std::move(*scored));
    }
  }

  std::stable_sort(matches.begin(), matches.end(),
                   [](const ScoredMatch& a, const ScoredMatch& b_item) {
                     if (a.exact != b_item.exact) {
                       return a.exact > b_item.exact;
                     }
                     if (a.covered != b_item.covered) {
                       return a.covered > b_item.covered;
                     }
                     if (a.score != b_item.score) {
                       return a.score > b_item.score;
                     }
                     return a.original_index < b_item.original_index;
                   });

  const std::size_t take = std::min(limit, matches.size());
  std::vector<ToolSearchMatch> out;
  out.reserve(take);
  for (std::size_t i = 0; i < take; ++i) {
    out.push_back(ToolSearchMatch{
        .name = std::move(matches[i].name),
        .score = matches[i].score,
    });
  }
  return out;
}

std::string ToCodemodeIdentifier(std::string_view name) {
  std::string out;
  out.reserve(name.size() + 1);
  for (const char ch : name) {
    const auto c = static_cast<unsigned char>(ch);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == '$') {
      out.push_back(ch);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty()) {
    return "_";
  }
  if (out[0] >= '0' && out[0] <= '9') {
    out.insert(out.begin(), '_');
  }
  return out;
}

bool MatchesToolPattern(std::string_view pattern,
                        std::string_view name) noexcept {
  // Simple glob matching where '*' matches any 0+ characters.
  std::size_t p = 0;
  std::size_t n = 0;
  std::size_t star_p = std::string_view::npos;
  std::size_t star_n = 0;
  while (n < name.size()) {
    if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_n = n;
    } else if (p < pattern.size() && pattern[p] == name[n]) {
      ++p;
      ++n;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1;
      n = ++star_n;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

}  // namespace pike::tools::detail
