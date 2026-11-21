#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace pike::config {

// Strips a UTF-8 BOM (`\xEF\xBB\xBF`) if present.
[[nodiscard]] std::string StripUtf8Bom(std::string_view input);

// Normalizes CRLF and CR line endings to LF.
[[nodiscard]] std::string NormalizeNewlines(std::string_view input);

// Parsed YAML frontmatter (flat key-value map sufficient for pi SKILL.md and
// prompts/*.md files) plus the trimmed Markdown body.
struct ParsedFrontmatter {
  std::map<std::string, std::string> fields{};
  std::string body{};

  [[nodiscard]] std::optional<std::string> GetString(
      std::string_view key) const;
  [[nodiscard]] std::optional<bool> GetBool(std::string_view key) const;
};

// Parses optional `---` ... `\n---` frontmatter at the start of a Markdown
// document, matching pi's utils/frontmatter.ts behavior.
[[nodiscard]] ParsedFrontmatter ParseFrontmatter(std::string_view content);

// Convenience helper returning only the Markdown body with frontmatter removed.
[[nodiscard]] std::string StripFrontmatter(std::string_view content);

}  // namespace pike::config
