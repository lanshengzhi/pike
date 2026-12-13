#include "ToolSearchRanker.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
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
  static constexpr auto kStopWords = std::to_array<std::string_view>({
      "a",  "an",  "and",  "are", "as",   "at", "be",
      "by", "for", "from", "in",  "is",   "it", "of",
      "on", "or",  "that", "the", "this", "to", "with",
  });
  return std::find(kStopWords.begin(), kStopWords.end(), w) != kStopWords.end();
}

constexpr bool IsAsciiAlphaNum(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

constexpr bool IsCjkTokenCodepoint(char32_t cp) noexcept {
  // CJK Unified Ideographs (BMP + Extension A + Compatibility + Extensions B-I)
  if ((cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
      (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F) ||
      (cp >= 0x30000 && cp <= 0x323AF)) {
    return true;
  }
  // Hiragana (excluding combining/punctuation marks at 0x3040)
  if (cp >= 0x3041 && cp <= 0x309F) return true;
  // Katakana (excluding U+30A0 double hyphen and U+30FB middle dot),
  // Katakana Phonetic Extensions, and Halfwidth Katakana letters.
  if ((cp >= 0x30A1 && cp <= 0x30FA) || (cp >= 0x30FC && cp <= 0x30FF) ||
      (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0xFF66 && cp <= 0xFF9F)) {
    return true;
  }
  // Hangul Syllables, Jamo, and Compatibility Jamo
  if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) ||
      (cp >= 0x3130 && cp <= 0x318F)) {
    return true;
  }
  return false;
}

constexpr bool IsUnicodeSeparatorOrPunct(char32_t cp) noexcept {
  if (cp == 0x00A0 || cp == 0x1680 || cp == 0x2028 || cp == 0x2029 ||
      cp == 0x202F || cp == 0x205F || cp == 0x3000 || cp == 0xFEFF) {
    return true;
  }
  if ((cp >= 0x00A1 && cp <= 0x00BF) || (cp >= 0x2000 && cp <= 0x206F) ||
      (cp >= 0x2E00 && cp <= 0x2E7F) || (cp >= 0x3000 && cp <= 0x303F) ||
      cp == 0x30A0 || cp == 0x30FB || (cp >= 0xFE10 && cp <= 0xFE1F) ||
      (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF01 && cp <= 0xFF0F) ||
      (cp >= 0xFF1A && cp <= 0xFF20) || (cp >= 0xFF3B && cp <= 0xFF40) ||
      (cp >= 0xFF5B && cp <= 0xFF65)) {
    return true;
  }
  return false;
}

constexpr char NormalizeFullwidthAscii(char32_t cp) noexcept {
  if (cp >= 0xFF10 && cp <= 0xFF19) {
    return static_cast<char>('0' + (cp - 0xFF10));
  }
  if (cp >= 0xFF21 && cp <= 0xFF3A) {
    return static_cast<char>('a' + (cp - 0xFF21));
  }
  if (cp >= 0xFF41 && cp <= 0xFF5A) {
    return static_cast<char>('a' + (cp - 0xFF41));
  }
  return '\0';
}

std::string Stem(std::string term) {
  if (term.size() > 4 && term.ends_with("ies")) {
    term.resize(term.size() - 3);
    term.push_back('y');
  } else if (term.size() > 4 &&
             (term.ends_with("ches") || term.ends_with("shes") ||
              term.ends_with("sses") || term.ends_with("xes") ||
              term.ends_with("zes"))) {
    term.resize(term.size() - 2);
  } else if (term.size() > 3 && term.ends_with("s") && !term.ends_with("ss")) {
    term.pop_back();
  }
  return term;
}

void FlushWordRun(std::string& word, std::vector<std::string>& tokens) {
  if (word.empty()) return;
  if (!IsStopWord(word)) {
    const bool all_lower_num =
        std::all_of(word.begin(), word.end(), [](char ch) {
          const auto u = static_cast<unsigned char>(ch);
          return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9');
        });
    if (all_lower_num) word = Stem(std::move(word));
    if (!word.empty() && !IsStopWord(word)) tokens.push_back(std::move(word));
  }
  word.clear();
}

void FlushCjkRun(std::vector<std::string>& cjk_run,
                 std::vector<std::string>& tokens) {
  if (cjk_run.empty()) return;
  for (const std::string& ch : cjk_run) {
    tokens.push_back(ch);
  }
  for (std::size_t i = 0; i + 1U < cjk_run.size(); ++i) {
    std::string bigram;
    bigram.reserve(cjk_run[i].size() + cjk_run[i + 1U].size());
    bigram.append(cjk_run[i]);
    bigram.append(cjk_run[i + 1U]);
    tokens.push_back(std::move(bigram));
  }
  cjk_run.clear();
}

std::string NormalizeExactName(std::string_view name) {
  const std::string_view trimmed = pike::TrimAscii(name);
  std::string out;
  out.reserve(trimmed.size());
  for (const char raw : trimmed) {
    const auto c = static_cast<unsigned char>(raw);
    if (c >= 'A' && c <= 'Z') {
      out.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '$') {
      out.push_back(raw);
    } else {
      out.push_back('_');
    }
  }
  return out;
}

pike::json::View ResolveLocalRef(std::string_view ref, pike::json::View root) {
  if (!ref.starts_with("#/")) return {};
  pike::json::View cur = root;
  for (std::size_t pos = 2; pos <= ref.size();) {
    const std::size_t slash = ref.find('/', pos);
    const std::string_view raw_seg = slash == std::string_view::npos
                                         ? ref.substr(pos)
                                         : ref.substr(pos, slash - pos);
    std::string key;
    key.reserve(raw_seg.size());
    for (std::size_t i = 0; i < raw_seg.size(); ++i) {
      if (raw_seg[i] == '~' && i + 1 < raw_seg.size() &&
          (raw_seg[i + 1] == '0' || raw_seg[i + 1] == '1')) {
        key.push_back(raw_seg[++i] == '1' ? '/' : '~');
      } else {
        key.push_back(raw_seg[i]);
      }
    }
    if (!cur.IsObject()) return {};
    cur = cur.Find(key);
    if (!cur) return {};
    if (slash == std::string_view::npos) break;
    pos = slash + 1;
  }
  return cur;
}

void CollectSchemaText(pike::json::View schema, pike::json::View root,
                       std::string& out,
                       std::unordered_set<std::string>& seen_refs) {
  if (!schema.IsObject()) return;
  auto append_non_ws = [&](std::string_view s) {
    if (!pike::HasNonWhitespace(s)) return;
    if (!out.empty()) out.push_back(' ');
    out.append(s);
  };
  if (const auto ref = schema.GetString("$ref");
      ref.has_value() && seen_refs.emplace(*ref).second) {
    if (const pike::json::View target = ResolveLocalRef(*ref, root)) {
      CollectSchemaText(target, root, out, seen_refs);
    }
  }
  if (const auto desc = schema.GetString("description")) append_non_ws(*desc);
  if (const pike::json::View props = schema.Find("properties");
      props.IsObject()) {
    for (auto it = props.ObjectIter(); it.Next();) {
      append_non_ws(it.Key());
      CollectSchemaText(it.Value(), root, out, seen_refs);
    }
  }
  if (const pike::json::View items = schema.Find("items")) {
    CollectSchemaText(items, root, out, seen_refs);
  }
  for (const std::string_view key : {"anyOf", "oneOf", "allOf"}) {
    if (const pike::json::View variants = schema.Find(key);
        variants.IsArray()) {
      for (auto it = variants.ArrayIter(); it.Next();) {
        CollectSchemaText(it.Value(), root, out, seen_refs);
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
                         std::size_t original_index, bool suppress_namespace) {
  IndexedDoc idx{.name = doc.name, .original_index = original_index};
  for (std::string& term : TokenizeToolSearch(doc.text)) {
    ++idx.text_counts[std::move(term)];
    ++idx.text_length;
  }
  for (std::string& term : TokenizeToolSearch(doc.name)) {
    idx.name_terms.insert(std::move(term));
  }
  const std::size_t sep = doc.name.rfind("__");
  const std::string_view local =
      sep == std::string_view::npos
          ? std::string_view{doc.name}
          : std::string_view{doc.name}.substr(sep + 2);
  std::unordered_set<std::string> seen_local;
  for (std::string& term : TokenizeToolSearch(local)) {
    if (seen_local.insert(term).second) {
      idx.local_name_terms.push_back(std::move(term));
    }
  }
  if (!suppress_namespace) {
    for (std::string& term : TokenizeToolSearch(doc.namespace_text)) {
      idx.namespace_terms.insert(std::move(term));
    }
  }
  return idx;
}

}  // namespace

std::vector<std::string> TokenizeToolSearch(std::string_view text) {
  std::vector<std::string> tokens;
  std::string word;
  std::vector<std::string> cjk_run;

  for (std::size_t i = 0; i < text.size();) {
    const auto raw = static_cast<unsigned char>(text[i]);
    if (raw < 0x80U) {
      FlushCjkRun(cjk_run, tokens);
      if (i > 0 && raw >= 'A' && raw <= 'Z') {
        const auto prev = static_cast<unsigned char>(text[i - 1U]);
        const bool prev_ld =
            (prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9');
        const bool camel_acron = prev >= 'A' && prev <= 'Z' &&
                                 i + 1U < text.size() && text[i + 1U] >= 'a' &&
                                 text[i + 1U] <= 'z';
        if (prev_ld || camel_acron) FlushWordRun(word, tokens);
      }
      if (IsAsciiAlphaNum(raw)) {
        word.push_back(pike::ToLowerAsciiChar(static_cast<char>(raw)));
      } else {
        FlushWordRun(word, tokens);
      }
      ++i;
      continue;
    }

    const std::size_t start = i;
    char32_t cp = 0;
    if (!pike::utf8::DecodeNext(text, i, cp)) {
      FlushWordRun(word, tokens);
      FlushCjkRun(cjk_run, tokens);
      ++i;
      continue;
    }
    if (IsUnicodeSeparatorOrPunct(cp)) {
      FlushWordRun(word, tokens);
      FlushCjkRun(cjk_run, tokens);
    } else if (IsCjkTokenCodepoint(cp)) {
      FlushWordRun(word, tokens);
      cjk_run.emplace_back(text.substr(start, i - start));
    } else if (const char fw = NormalizeFullwidthAscii(cp); fw != '\0') {
      FlushCjkRun(cjk_run, tokens);
      word.push_back(fw);
    } else {
      FlushCjkRun(cjk_run, tokens);
      word.append(text.substr(start, i - start));
    }
  }

  FlushWordRun(word, tokens);
  FlushCjkRun(cjk_run, tokens);
  return tokens;
}

ToolSearchDocument CreateToolSearchDocument(
    std::string_view name, std::string_view description,
    std::string_view parameters_json, std::string_view namespace_name,
    std::string_view namespace_description,
    std::string_view namespace_instructions) {
  std::string text;
  if (pike::HasNonWhitespace(description)) text.assign(description);
  if (!parameters_json.empty()) {
    if (auto doc = pike::json::ParseDoc(parameters_json); doc.has_value()) {
      std::unordered_set<std::string> seen_refs;
      CollectSchemaText(doc->Root(), doc->Root(), text, seen_refs);
    }
  }
  std::string ns_text;
  for (const std::string_view piece :
       {namespace_name, namespace_description, namespace_instructions}) {
    if (piece.empty()) continue;
    if (!ns_text.empty()) ns_text.push_back(' ');
    ns_text.append(piece);
  }
  return ToolSearchDocument{std::string{name}, std::move(text),
                            std::move(ns_text)};
}

std::vector<ToolSearchMatch> RankToolSearch(
    std::string_view query, const std::vector<ToolSearchDocument>& documents,
    std::size_t limit, double k1, double b) {
  std::vector<std::string> query_terms;
  std::unordered_set<std::string> query_set;
  for (std::string& term : TokenizeToolSearch(query)) {
    if (query_set.insert(term).second) query_terms.push_back(std::move(term));
  }
  if (query_terms.empty() || documents.empty() || limit == 0) return {};

  // When every candidate shares the same namespace_text (e.g. single-namespace
  // search), suppress namespace_text so shared namespace tokens do not match
  // every candidate or flatten BM25 IDF scores.
  const bool suppress_namespace = [&]() {
    if (documents.size() < 2U) return false;
    const std::string_view first_ns = documents.front().namespace_text;
    if (first_ns.empty()) return false;
    return std::all_of(documents.begin() + 1, documents.end(),
                       [&](const ToolSearchDocument& doc) {
                         return doc.namespace_text == first_ns;
                       });
  }();

  std::vector<IndexedDoc> indexed;
  indexed.reserve(documents.size());
  double total_length = 0.0;
  for (std::size_t i = 0; i < documents.size(); ++i) {
    indexed.push_back(IndexDocument(documents[i], i, suppress_namespace));
    total_length += static_cast<double>(indexed.back().text_length);
  }
  const double avg_len =
      total_length > 0.0 ? total_length / static_cast<double>(indexed.size())
                         : 1.0;

  std::unordered_map<std::string, double> idf;
  double full_name_bonus = 0.0;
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
    const double val = std::log(1.0 + (n_docs - df + 0.5) / (df + 0.5));
    idf.emplace(term, val);
    full_name_bonus += val;
  }

  const std::string exact_query = NormalizeExactName(query);
  const std::string exact_suffix = "__" + exact_query;

  struct Scored {
    std::string name{};
    double score{0.0};
    std::size_t covered{0};
    bool exact{false};
    std::size_t idx{0};
  };
  std::vector<Scored> matches;
  for (const IndexedDoc& doc : indexed) {
    const double norm =
        k1 * (1.0 - b + (b * static_cast<double>(doc.text_length)) / avg_len);
    double score = 0.0;
    std::size_t covered = 0;
    for (const std::string& term : query_terms) {
      const auto it = doc.text_counts.find(term);
      const double count =
          it == doc.text_counts.end() ? 0.0 : static_cast<double>(it->second);
      const double w =
          (doc.name_terms.contains(term) ? 3.0 : 0.0) +
          (doc.namespace_terms.contains(term) ? 0.5 : 0.0) +
          (count > 0.0 ? (count * (k1 + 1.0)) / (count + norm) : 0.0);
      if (w > 0.0) ++covered;
      score += idf.at(term) * w;
    }
    if (score == 0.0) continue;
    if (!doc.local_name_terms.empty() &&
        std::all_of(
            doc.local_name_terms.begin(), doc.local_name_terms.end(),
            [&](const std::string& t) { return query_set.contains(t); })) {
      score += full_name_bonus;
    }
    const std::string norm_name = NormalizeExactName(doc.name);
    const bool exact =
        !exact_query.empty() &&
        (norm_name == exact_query || norm_name.ends_with(exact_suffix));
    matches.push_back({doc.name, score, covered, exact, doc.original_index});
  }

  std::stable_sort(matches.begin(), matches.end(),
                   [](const Scored& a, const Scored& b_item) {
                     if (a.exact != b_item.exact) return a.exact > b_item.exact;
                     if (a.covered != b_item.covered) {
                       return a.covered > b_item.covered;
                     }
                     if (a.score != b_item.score) return a.score > b_item.score;
                     return a.idx < b_item.idx;
                   });

  const std::size_t take = std::min(limit, matches.size());
  std::vector<ToolSearchMatch> out;
  out.reserve(take);
  for (std::size_t i = 0; i < take; ++i) {
    out.push_back({std::move(matches[i].name), matches[i].score});
  }
  return out;
}

bool MatchesToolPattern(std::string_view pattern,
                        std::string_view name) noexcept {
  std::size_t p = 0, n = 0, star_p = std::string_view::npos, star_n = 0;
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
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

}  // namespace pike::tools::detail
