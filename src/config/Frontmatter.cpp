#include "pike/config/Frontmatter.hpp"

#include "ConfigUtil.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {
namespace {

using detail::TrimAscii;

std::string UnquoteYamlScalar(std::string_view raw) {
  const std::string_view trimmed = TrimAscii(raw);
  if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
    std::string out;
    out.reserve(trimmed.size() - 2);
    for (std::size_t i = 1; i + 1 < trimmed.size(); ++i) {
      if (trimmed[i] == '\\' && i + 2 < trimmed.size()) {
        const char next = trimmed[++i];
        switch (next) {
          case 'n':
            out.push_back('\n');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case 't':
            out.push_back('\t');
            break;
          case '\\':
            out.push_back('\\');
            break;
          case '"':
            out.push_back('"');
            break;
          default:
            out.push_back(next);
            break;
        }
      } else {
        out.push_back(trimmed[i]);
      }
    }
    return out;
  }
  if (trimmed.size() >= 2 && trimmed.front() == '\'' &&
      trimmed.back() == '\'') {
    std::string out;
    out.reserve(trimmed.size() - 2);
    for (std::size_t i = 1; i + 1 < trimmed.size(); ++i) {
      if (trimmed[i] == '\'' && i + 2 < trimmed.size() &&
          trimmed[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else {
        out.push_back(trimmed[i]);
      }
    }
    return out;
  }
  return std::string{trimmed};
}

std::string LowercaseAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::vector<std::string_view> SplitLines(std::string_view text) {
  std::vector<std::string_view> lines;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.push_back(text.substr(pos));
      break;
    }
    lines.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return lines;
}

std::size_t LeadingSpaces(std::string_view line) {
  std::size_t count = 0;
  while (count < line.size() && line[count] == ' ') {
    ++count;
  }
  return count;
}

struct ClosingDelimiter {
  std::size_t end_index = std::string::npos;
  std::size_t after_delim = std::string::npos;
};

std::optional<ClosingDelimiter> FindClosingDelimiter(
    std::string_view normalized, std::size_t first_nl) {
  std::size_t search = first_nl;
  while (search < normalized.size()) {
    const std::size_t found = normalized.find("\n---", search);
    if (found == std::string::npos) {
      return std::nullopt;
    }
    const std::size_t delim_end = found + 4;
    const std::size_t line_end = normalized.find('\n', delim_end);
    const std::string_view trailing =
        line_end == std::string::npos
            ? normalized.substr(delim_end)
            : normalized.substr(delim_end, line_end - delim_end);
    if (TrimAscii(trailing).empty()) {
      return ClosingDelimiter{
          .end_index = found,
          .after_delim =
              line_end == std::string::npos ? normalized.size() : line_end + 1,
      };
    }
    search = delim_end;
  }
  return std::nullopt;
}

std::string ConsumeYamlBlockScalar(const std::vector<std::string_view>& lines,
                                   std::size_t& i, bool folded) {
  std::string block;
  std::optional<std::size_t> block_indent;
  while (i + 1 < lines.size()) {
    const std::string_view next_line = lines[i + 1];
    if (TrimAscii(next_line).empty()) {
      block.push_back('\n');
      ++i;
      continue;
    }
    const std::size_t indent = LeadingSpaces(next_line);
    if (indent == 0) {
      break;
    }
    if (!block_indent.has_value()) {
      block_indent = indent;
    }
    const std::size_t strip = std::min(indent, *block_indent);
    const std::string_view content_part = next_line.substr(strip);
    if (!block.empty() && block.back() != '\n') {
      block.push_back(folded ? ' ' : '\n');
    }
    block.append(content_part.data(), content_part.size());
    ++i;
  }
  return std::string{TrimAscii(block)};
}

}  // namespace

std::string StripUtf8Bom(std::string_view input) {
  if (input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xEF &&
      static_cast<unsigned char>(input[1]) == 0xBB &&
      static_cast<unsigned char>(input[2]) == 0xBF) {
    return std::string{input.substr(3)};
  }
  return std::string{input};
}

std::string NormalizeNewlines(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < input.size() && input[i + 1] == '\n') {
        ++i;
      }
    } else {
      out.push_back(input[i]);
    }
  }
  return out;
}

std::optional<std::string> ParsedFrontmatter::GetString(
    std::string_view key) const {
  const auto it = fields.find(std::string{key});
  if (it == fields.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<bool> ParsedFrontmatter::GetBool(std::string_view key) const {
  const auto it = fields.find(std::string{key});
  if (it == fields.end()) {
    return std::nullopt;
  }
  const std::string lower = LowercaseAscii(TrimAscii(it->second));
  if (lower == "true") {
    return true;
  }
  if (lower == "false") {
    return false;
  }
  return std::nullopt;
}

ParsedFrontmatter ParseFrontmatter(std::string_view content) {
  const std::string normalized = NormalizeNewlines(StripUtf8Bom(content));
  ParsedFrontmatter result;

  if (!normalized.starts_with("---")) {
    result.body = normalized;
    return result;
  }
  // Ensure the opening delimiter line contains only `---` and optional spaces.
  const std::size_t first_nl = normalized.find('\n');
  if (first_nl == std::string::npos) {
    result.body = normalized;
    return result;
  }
  if (!TrimAscii(std::string_view{normalized}.substr(3, first_nl - 3))
           .empty()) {
    result.body = normalized;
    return result;
  }

  // Locate closing `\n---` delimiter on its own line.
  const auto closing = FindClosingDelimiter(normalized, first_nl);
  if (!closing.has_value()) {
    result.body = normalized;
    return result;
  }

  const std::string_view yaml_block = std::string_view{normalized}.substr(
      first_nl + 1, closing->end_index - (first_nl + 1));
  result.body = std::string{
      TrimAscii(std::string_view{normalized}.substr(closing->after_delim))};

  const std::vector<std::string_view> lines = SplitLines(yaml_block);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view line = lines[i];
    const std::string_view trimmed = TrimAscii(line);
    if (trimmed.empty() || trimmed.front() == '#' || LeadingSpaces(line) > 0) {
      continue;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const std::string key{TrimAscii(line.substr(0, colon))};
    if (key.empty()) {
      continue;
    }
    const std::string_view raw_val = TrimAscii(line.substr(colon + 1));

    // Support YAML folded (`>`, `>-`) and literal (`|`, `|-`) block scalars.
    if (raw_val == "|" || raw_val == "|-" || raw_val == ">" ||
        raw_val == ">-") {
      result.fields[key] =
          ConsumeYamlBlockScalar(lines, i, raw_val.front() == '>');
      continue;
    }

    result.fields[key] = UnquoteYamlScalar(raw_val);
  }

  return result;
}

std::string StripFrontmatter(std::string_view content) {
  return ParseFrontmatter(content).body;
}

}  // namespace pike::config
