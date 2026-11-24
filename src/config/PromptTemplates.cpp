#include "pike/config/PromptTemplates.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

using detail::ReadTextFile;
using detail::TrimAscii;

bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

std::optional<std::size_t> ParseDecimal(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  std::size_t val = 0;
  for (char c : s) {
    if (!IsAsciiDigit(c)) {
      return std::nullopt;
    }
    val = val * 10 + static_cast<std::size_t>(c - '0');
  }
  return val;
}

std::string JoinArgs(const std::vector<std::string>& args, std::size_t start,
                     std::optional<std::size_t> length = std::nullopt) {
  if (start >= args.size()) {
    return {};
  }
  const std::size_t end =
      length.has_value() ? std::min(args.size(), start + *length) : args.size();
  std::string out;
  for (std::size_t i = start; i < end; ++i) {
    if (i > start) {
      out.push_back(' ');
    }
    out += args[i];
  }
  return out;
}

struct SingleTemplateResult {
  std::optional<PromptTemplate> tmpl{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

SingleTemplateResult LoadTemplateFromFile(const std::string& file_path,
                                          ResourceScope scope) {
  SingleTemplateResult out;
  std::string read_err;
  const auto raw = ReadTextFile(file_path, read_err);
  if (!raw.has_value()) {
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "prompt",
        .path = file_path,
        .message = "failed to read prompt template file: " + read_err,
    });
    return out;
  }

  const ParsedFrontmatter fm = ParseFrontmatter(*raw);
  std::string name = fs::path{file_path}.filename().string();
  if (name.ends_with(".md")) {
    name.resize(name.size() - 3);
  }

  std::string description = fm.GetString("description").value_or(std::string{});
  if (description.empty()) {
    std::size_t pos = 0;
    while (pos <= fm.body.size()) {
      const std::size_t nl = fm.body.find('\n', pos);
      const std::string_view line =
          nl == std::string_view::npos
              ? std::string_view{fm.body}.substr(pos)
              : std::string_view{fm.body}.substr(pos, nl - pos);
      if (!TrimAscii(line).empty()) {
        description = std::string{line.substr(0, 60)};
        if (line.size() > 60) {
          description += "...";
        }
        break;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
  }

  std::optional<std::string> argument_hint = fm.GetString("argument-hint");
  if (argument_hint.has_value() && argument_hint->empty()) {
    argument_hint.reset();
  }

  out.tmpl = PromptTemplate{
      .name = std::move(name),
      .description = std::move(description),
      .argument_hint = std::move(argument_hint),
      .content = fm.body,
      .file_path = file_path,
      .scope = scope,
  };
  return out;
}

void LoadTemplatesFromDir(const std::string& dir, ResourceScope scope,
                          std::vector<PromptTemplate>& templates_out,
                          std::vector<ResourceDiagnostic>& diagnostics_out) {
  std::error_code ec;
  const fs::path root{dir};
  if (!fs::is_directory(root, ec) || ec) {
    return;
  }
  const std::vector<fs::directory_entry> entries =
      detail::ReadSortedDirEntries(root);
  if (entries.empty()) {
    return;
  }

  for (const fs::directory_entry& entry : entries) {
    const std::string fname = entry.path().filename().string();
    if (fname.empty() || fname.front() == '.' || !fname.ends_with(".md")) {
      continue;
    }
    ec.clear();
    if (!fs::is_regular_file(entry.path(), ec) || ec) {
      continue;
    }
    SingleTemplateResult loaded =
        LoadTemplateFromFile(entry.path().string(), scope);
    if (loaded.tmpl.has_value()) {
      templates_out.push_back(std::move(*loaded.tmpl));
    }
    for (auto& d : loaded.diagnostics) {
      diagnostics_out.push_back(std::move(d));
    }
  }
}

}  // namespace

std::vector<std::string> ParseCommandArgs(std::string_view args_string) {
  std::vector<std::string> args;
  std::string current;
  bool has_token = false;
  char in_quote = '\0';
  std::size_t quote_start = 0;

  for (std::size_t i = 0; i < args_string.size(); ++i) {
    const char ch = args_string[i];
    if (in_quote != '\0') {
      if (ch == '\\' && i + 1 < args_string.size() &&
          args_string[i + 1] == in_quote) {
        current.push_back(in_quote);
        ++i;
      } else if (ch == in_quote) {
        in_quote = '\0';
      } else {
        current.push_back(ch);
      }
    } else if ((ch == '"' || ch == '\'') && !has_token) {
      in_quote = ch;
      quote_start = i;
      has_token = true;
    } else if (IsAsciiSpace(ch)) {
      if (has_token) {
        args.push_back(std::move(current));
        current.clear();
        has_token = false;
      }
    } else {
      current.push_back(ch);
      has_token = true;
    }

    if (in_quote != '\0' && i + 1 == args_string.size()) {
      // Unclosed quote: re-read from quote_start treating the quote as literal.
      in_quote = '\0';
      current.assign(1, args_string[quote_start]);
      i = quote_start;
    }
  }

  if (has_token) {
    args.push_back(std::move(current));
  }
  return args;
}

namespace {

bool TrySubstituteDefaultExpr(std::string_view inner,
                              const std::vector<std::string>& args,
                              std::string_view all_args, std::string& out) {
  const std::size_t sep = inner.find(":-");
  if (sep == std::string_view::npos) {
    return false;
  }
  const std::string_view target = inner.substr(0, sep);
  const std::string_view default_val = inner.substr(sep + 2);
  if (target == "@" || target == "ARGUMENTS") {
    out += all_args.empty() ? default_val : all_args;
    return true;
  }
  const auto idx = ParseDecimal(target);
  if (!idx.has_value()) {
    return false;
  }
  std::string_view val;
  if (*idx >= 1 && *idx - 1 < args.size()) {
    val = args[*idx - 1];
  }
  out += val.empty() ? default_val : val;
  return true;
}

bool TrySubstituteSliceExpr(std::string_view inner,
                            const std::vector<std::string>& args,
                            std::string& out) {
  if (!inner.starts_with("@:")) {
    return false;
  }
  const std::string_view rest = inner.substr(2);
  const std::size_t second_colon = rest.find(':');
  if (second_colon == std::string_view::npos) {
    const auto start_1 = ParseDecimal(rest);
    if (!start_1.has_value()) {
      return false;
    }
    const std::size_t start = *start_1 == 0 ? 0 : *start_1 - 1;
    out += JoinArgs(args, start);
    return true;
  }
  const auto start_1 = ParseDecimal(rest.substr(0, second_colon));
  const auto len = ParseDecimal(rest.substr(second_colon + 1));
  if (!start_1.has_value() || !len.has_value()) {
    return false;
  }
  const std::size_t start = *start_1 == 0 ? 0 : *start_1 - 1;
  out += JoinArgs(args, start, len);
  return true;
}

bool TrySubstituteBracedExpr(std::string_view content, std::size_t& i,
                             const std::vector<std::string>& args,
                             std::string_view all_args, std::string& out) {
  if (i + 1 >= content.size() || content[i + 1] != '{') {
    return false;
  }
  const std::size_t close = content.find('}', i + 2);
  if (close == std::string_view::npos) {
    return false;
  }
  const std::string_view inner = content.substr(i + 2, close - (i + 2));
  if (TrySubstituteDefaultExpr(inner, args, all_args, out) ||
      TrySubstituteSliceExpr(inner, args, out)) {
    i = close + 1;
    return true;
  }
  return false;
}

}  // namespace

std::string SubstituteTemplateArgs(std::string_view content,
                                   const std::vector<std::string>& args) {
  const std::string all_args = JoinArgs(args, 0);
  std::string out;
  out.reserve(content.size());

  std::size_t i = 0;
  while (i < content.size()) {
    if (content[i] != '$') {
      out.push_back(content[i++]);
      continue;
    }

    // Form 1 & 2: ${...}
    if (TrySubstituteBracedExpr(content, i, args, all_args, out)) {
      continue;
    }

    // Form 3: $ARGUMENTS
    if (content.substr(i + 1).starts_with("ARGUMENTS")) {
      out += all_args;
      i += 1 + 9;
      continue;
    }

    // Form 4: $@
    if (i + 1 < content.size() && content[i + 1] == '@') {
      out += all_args;
      i += 2;
      continue;
    }

    // Form 5: $\d+
    if (i + 1 < content.size() && IsAsciiDigit(content[i + 1])) {
      std::size_t end = i + 1;
      while (end < content.size() && IsAsciiDigit(content[end])) {
        ++end;
      }
      const auto idx = ParseDecimal(content.substr(i + 1, end - (i + 1)));
      if (idx.has_value() && *idx >= 1 && *idx - 1 < args.size()) {
        out += args[*idx - 1];
      }
      i = end;
      continue;
    }

    out.push_back(content[i++]);
  }
  return out;
}

LoadPromptTemplatesResult LoadPromptTemplates(
    const LoadPromptTemplatesOptions& options) {
  const std::string resolved_cwd = ResolvePath(options.cwd);
  const std::string resolved_config_dir = options.config_dir.empty()
                                              ? std::string{}
                                              : ResolvePath(options.config_dir);

  LoadPromptTemplatesResult out;
  std::unordered_map<std::string, std::size_t> by_name;
  std::vector<ResourceDiagnostic> collision_diagnostics;

  auto add_loaded = [&](std::vector<PromptTemplate> loaded,
                        std::vector<ResourceDiagnostic> diags) {
    for (auto& d : diags) {
      out.diagnostics.push_back(std::move(d));
    }
    for (PromptTemplate& tmpl : loaded) {
      if (const auto it = by_name.find(tmpl.name); it != by_name.end()) {
        collision_diagnostics.push_back(ResourceDiagnostic{
            .severity = DiagnosticSeverity::kCollision,
            .scope = "prompt",
            .path = tmpl.file_path,
            .message = "name \"/" + tmpl.name + "\" collision",
            .collision =
                ResourceCollision{
                    .resource_type = "prompt",
                    .name = tmpl.name,
                    .winner_path = out.templates[it->second].file_path,
                    .loser_path = tmpl.file_path,
                },
        });
      } else {
        by_name[tmpl.name] = out.templates.size();
        out.templates.push_back(std::move(tmpl));
      }
    }
  };

  auto load_path_entry = [&](std::string_view raw_path, ResourceScope scope,
                             DiagnosticSeverity missing_severity) {
    const std::string resolved = ResolvePath(TrimAscii(raw_path), resolved_cwd);
    std::error_code ec;
    if (!fs::exists(fs::path{resolved}, ec) || ec) {
      out.diagnostics.push_back(ResourceDiagnostic{
          .severity = missing_severity,
          .scope = "prompt",
          .path = resolved,
          .message = "Prompt template path does not exist",
      });
      return;
    }
    if (fs::is_directory(fs::path{resolved}, ec) && !ec) {
      std::vector<PromptTemplate> loaded;
      std::vector<ResourceDiagnostic> diags;
      LoadTemplatesFromDir(resolved, scope, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));
      return;
    }
    ec.clear();
    if (fs::is_regular_file(fs::path{resolved}, ec) && !ec &&
        resolved.ends_with(".md")) {
      SingleTemplateResult loaded = LoadTemplateFromFile(resolved, scope);
      std::vector<PromptTemplate> one;
      if (loaded.tmpl.has_value()) {
        one.push_back(std::move(*loaded.tmpl));
      }
      add_loaded(std::move(one), std::move(loaded.diagnostics));
      return;
    }
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "prompt",
        .path = resolved,
        .message = "prompt template path is not a markdown file",
    });
  };

  if (options.include_defaults) {
    if (options.project_trusted) {
      std::vector<PromptTemplate> loaded;
      std::vector<ResourceDiagnostic> diags;
      LoadTemplatesFromDir(ProjectPromptsDir(resolved_cwd),
                           ResourceScope::kProject, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));
    }
    if (!resolved_config_dir.empty()) {
      std::vector<PromptTemplate> loaded;
      std::vector<ResourceDiagnostic> diags;
      LoadTemplatesFromDir(UserPromptsDir(resolved_config_dir),
                           ResourceScope::kUser, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));
    }
    for (const std::string& raw : options.settings_prompt_paths) {
      load_path_entry(raw, ResourceScope::kExplicit,
                      DiagnosticSeverity::kWarning);
    }
  }

  for (const std::string& raw : options.explicit_prompt_paths) {
    load_path_entry(raw, ResourceScope::kExplicit, DiagnosticSeverity::kError);
  }

  for (auto& d : collision_diagnostics) {
    out.diagnostics.push_back(std::move(d));
  }
  return out;
}

std::string ExpandPromptTemplate(std::string_view text,
                                 const std::vector<PromptTemplate>& templates) {
  if (!text.starts_with('/')) {
    return std::string{text};
  }
  const std::size_t space = text.find_first_of(" \t\r\n");
  const std::string_view name = space == std::string_view::npos
                                    ? text.substr(1)
                                    : text.substr(1, space - 1);
  if (name.empty()) {
    return std::string{text};
  }
  std::string_view args_str;
  if (space != std::string_view::npos) {
    std::size_t arg_start = space;
    while (arg_start < text.size() && IsAsciiSpace(text[arg_start])) {
      ++arg_start;
    }
    args_str = text.substr(arg_start);
  }

  for (const PromptTemplate& tmpl : templates) {
    if (tmpl.name == name) {
      const std::vector<std::string> args = ParseCommandArgs(args_str);
      return SubstituteTemplateArgs(tmpl.content, args);
    }
  }
  return std::string{text};
}

}  // namespace pike::config
