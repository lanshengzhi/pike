#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace pike {

struct GitIgnoreRule {
  std::string pattern{};
  bool negated{false};
  bool dir_only{false};
  bool anchored{false};
};

// Matches `text` against a single glob pattern supporting `*`, `**`, `**/`,
// `?`, `[...]` (with `!`/`^` negation and `a-z` ranges), and backslash escapes.
[[nodiscard]] bool MatchGlob(std::string_view pattern, std::string_view text,
                             bool ignore_case = false);

// Parses `.gitignore`-syntax rules and appends them to `out`.
void ParseGitIgnoreContent(std::string_view content,
                           std::vector<GitIgnoreRule>& out);

// Evaluates a parsed gitignore rule against `layer_rel_path` (when anchored)
// or `basename` (when unanchored).
[[nodiscard]] bool MatchGitIgnoreRule(const GitIgnoreRule& rule,
                                      std::string_view layer_rel_path,
                                      std::string_view basename, bool is_dir);

}  // namespace pike
