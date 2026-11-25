#include "BuiltinSearchTools.hpp"

#include "pike/support/ImageUtils.hpp"

#include <glaze/glaze.hpp>

#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;

std::vector<std::string_view> SplitLinesForCounting(std::string_view content) {
  std::vector<std::string_view> lines;
  if (content.empty()) {
    return lines;
  }
  std::size_t pos = 0;
  while (pos <= content.size()) {
    const std::size_t nl = content.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.push_back(content.substr(pos));
      break;
    }
    lines.push_back(content.substr(pos, nl - pos));
    pos = nl + 1;
    if (pos == content.size()) {
      break;  // Trailing newline does not add an empty trailing line.
    }
  }
  return lines;
}

bool IsBlankLine(std::string_view line) {
  for (const char c : line) {
    if (std::isspace(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
  }
  return true;
}

std::string TruncateUtf8FromEnd(std::string_view str, std::size_t max_bytes) {
  if (str.size() <= max_bytes) {
    return std::string{str};
  }
  std::size_t start = str.size() - max_bytes;
  while (start < str.size() &&
         (static_cast<unsigned char>(str[start]) & 0xC0U) == 0x80U) {
    ++start;
  }
  return std::string{str.substr(start)};
}

std::string ParentPath(std::string_view absolute) {
  if (absolute.empty() || absolute == "/") {
    return "/";
  }
  const std::size_t slash = absolute.find_last_of('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string{absolute.substr(0, slash)};
}

std::string JoinPath(std::string_view parent, std::string_view child) {
  if (parent == "/") {
    return "/" + std::string{child};
  }
  return std::string{parent} + "/" + std::string{child};
}

std::string NormalizeUnicodeSpaces(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size();) {
    const auto b0 = static_cast<unsigned char>(input[i]);
    // U+00A0 (C2 A0) NBSP
    if (b0 == 0xC2 && i + 1 < input.size() &&
        static_cast<unsigned char>(input[i + 1]) == 0xA0) {
      out.push_back(' ');
      i += 2;
      continue;
    }
    // U+2000..U+200A, U+202F, U+205F (E2 80 80..8A, E2 80 AF, E2 81 9F)
    if (b0 == 0xE2 && i + 2 < input.size()) {
      const auto b1 = static_cast<unsigned char>(input[i + 1]);
      const auto b2 = static_cast<unsigned char>(input[i + 2]);
      if ((b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xAF)) ||
          (b1 == 0x81 && b2 == 0x9F)) {
        out.push_back(' ');
        i += 3;
        continue;
      }
    }
    // U+3000 (E3 80 80) ideographic space
    if (b0 == 0xE3 && i + 2 < input.size() &&
        static_cast<unsigned char>(input[i + 1]) == 0x80 &&
        static_cast<unsigned char>(input[i + 2]) == 0x80) {
      out.push_back(' ');
      i += 3;
      continue;
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

std::string ResolveHomeDir() {
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::string{home};
  }
  if (struct passwd* pw = ::getpwuid(::getuid());
      pw != nullptr && pw->pw_dir != nullptr) {
    return std::string{pw->pw_dir};
  }
  return {};
}

std::optional<std::string> FindExecutableInPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return std::nullopt;
  }
  std::string_view remaining{path_env};
  while (!remaining.empty()) {
    const std::size_t colon = remaining.find(':');
    const std::string_view dir = colon == std::string_view::npos
                                     ? remaining
                                     : remaining.substr(0, colon);
    if (!dir.empty()) {
      std::string candidate = std::string{dir};
      if (candidate.back() != '/') {
        candidate.push_back('/');
      }
      candidate.append(name.data(), name.size());
      if (::access(candidate.c_str(), X_OK) == 0) {
        return candidate;
      }
    }
    if (colon == std::string_view::npos) {
      break;
    }
    remaining.remove_prefix(colon + 1);
  }
  return std::nullopt;
}

bool CaseInsensitiveLess(std::string_view a, std::string_view b) {
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    const int ca = std::tolower(static_cast<unsigned char>(a[i]));
    const int cb = std::tolower(static_cast<unsigned char>(b[i]));
    if (ca != cb) {
      return ca < cb;
    }
  }
  if (a.size() != b.size()) {
    return a.size() < b.size();
  }
  return a < b;
}

std::string StripLeadingDotSlash(std::string_view glob) {
  std::string_view out = glob;
  bool negated = false;
  if (!out.empty() && out.front() == '!') {
    negated = true;
    out.remove_prefix(1);
  }
  while (out.starts_with("./")) {
    out.remove_prefix(2);
  }
  return negated ? ("!" + std::string{out}) : std::string{out};
}

std::string EscapeFdGlob(std::string_view path) {
  std::string out;
  out.reserve(path.size() + 8);
  while (!path.empty() && path.back() == '/') {
    path.remove_suffix(1);
  }
  for (const char c : path) {
    if (c == '\\' || c == '*' || c == '?' || c == '[' || c == ']' || c == '{' ||
        c == '}') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

bool IsAllLowercase(std::string_view s) {
  for (const char c : s) {
    if (c >= 'A' && c <= 'Z') {
      return false;
    }
  }
  return true;
}

std::string RelativizePath(const std::string& result_path,
                           const std::string& search_path) {
  const bool had_trailing_slash =
      !result_path.empty() && result_path.back() == '/';
  std::string rel;
  if (!result_path.empty() && result_path.front() == '/') {
    std::error_code ec;
    const fs::path r = fs::path{result_path}.lexically_relative(search_path);
    rel = r.empty() ? result_path : r.generic_string();
  } else {
    rel = result_path;
  }
  while (rel.starts_with("./")) {
    rel.erase(0, 2);
  }
  if (had_trailing_slash && !rel.empty() && rel.back() != '/') {
    rel.push_back('/');
  }
  return rel;
}

void StepGlobSingleStar(const std::vector<std::uint8_t>& prev,
                        std::string_view text,
                        std::vector<std::uint8_t>& curr) {
  const std::size_t tlen = text.size();
  for (std::size_t j = 0; j <= tlen; ++j) {
    if (prev[j] == 0) {
      continue;
    }
    curr[j] = 1;
    for (std::size_t k = j; k < tlen && text[k] != '/'; ++k) {
      curr[k + 1] = 1;
    }
  }
}

void StepGlobDoubleStar(const std::vector<std::uint8_t>& prev,
                        std::vector<std::uint8_t>& curr) {
  std::uint8_t seen = 0;
  for (std::size_t j = 0; j < prev.size(); ++j) {
    seen = (seen != 0 || prev[j] != 0) ? 1 : 0;
    curr[j] = seen;
  }
}

// Simple glob matching supporting `*`, `**`, `?` for C++ fallback.
bool MatchGlobSimple(std::string_view pattern, std::string_view text,
                     bool ignore_case) {
  auto eq = [ignore_case](char a, char b) {
    if (!ignore_case) return a == b;
    return std::tolower(static_cast<unsigned char>(a)) ==
           std::tolower(static_cast<unsigned char>(b));
  };
  const std::size_t plen = pattern.size();
  const std::size_t tlen = text.size();
  if (tlen == std::numeric_limits<std::size_t>::max()) {
    return false;
  }
  std::vector<std::uint8_t> prev(tlen + 1, 0);
  std::vector<std::uint8_t> curr(tlen + 1, 0);
  prev[0] = 1;
  for (std::size_t i = 0; i < plen; ++i) {
    std::fill(curr.begin(), curr.end(), std::uint8_t{0});
    if (pattern[i] == '*') {
      if (i + 1 < plen && pattern[i + 1] == '*') {
        ++i;
        StepGlobDoubleStar(prev, curr);
      } else {
        StepGlobSingleStar(prev, text, curr);
      }
    } else if (pattern[i] == '?') {
      for (std::size_t j = 0; j < tlen; ++j) {
        if (prev[j] != 0 && text[j] != '/') {
          curr[j + 1] = 1;
        }
      }
    } else {
      for (std::size_t j = 0; j < tlen; ++j) {
        if (prev[j] != 0 && eq(pattern[i], text[j])) {
          curr[j + 1] = 1;
        }
      }
    }
    prev.swap(curr);
  }
  return prev[tlen] != 0;
}

std::string DecodeRgTextField(const glz::generic* obj) {
  if (obj == nullptr || !obj->is_object()) {
    return {};
  }
  const auto& map = obj->get_object();
  if (const auto it = map.find("text");
      it != map.end() && it->second.is_string()) {
    return it->second.get_string();
  }
  if (const auto it = map.find("bytes");
      it != map.end() && it->second.is_string()) {
    auto decoded = pike::Base64Decode(it->second.get_string());
    if (decoded.has_value()) {
      return std::move(*decoded);
    }
  }
  return {};
}

std::string FormatGrepPath(const std::string& file_path,
                           const std::string& search_path, bool is_directory) {
  if (is_directory) {
    std::string rel = RelativizePath(file_path, search_path);
    if (!rel.empty() && !rel.starts_with("..")) {
      return rel;
    }
  }
  return fs::path{file_path}.filename().string();
}

struct RgEventLine {
  std::string file_path{};
  std::uint64_t line_number{0};
  std::string line_text{};
  bool is_match{false};
};

std::optional<RgEventLine> ParseRgEventLine(std::string_view line) {
  glz::generic ev{};
  if (glz::read<glz::opts{.error_on_unknown_keys = false}>(ev, line) ||
      !ev.is_object()) {
    return std::nullopt;
  }
  const auto& obj = ev.get_object();
  const auto type_it = obj.find("type");
  if (type_it == obj.end() || !type_it->second.is_string()) {
    return std::nullopt;
  }
  const std::string& ev_type = type_it->second.get_string();
  const bool is_match = (ev_type == "match");
  if (!is_match && ev_type != "context") {
    return std::nullopt;
  }
  const auto data_it = obj.find("data");
  if (data_it == obj.end() || !data_it->second.is_object()) {
    return std::nullopt;
  }
  const auto& data_obj = data_it->second.get_object();
  const auto path_it = data_obj.find("path");
  const auto ln_it = data_obj.find("line_number");
  const auto lines_it = data_obj.find("lines");
  if (path_it == data_obj.end() || ln_it == data_obj.end() ||
      !ln_it->second.is_number() || lines_it == data_obj.end()) {
    return std::nullopt;
  }
  std::string file_path = DecodeRgTextField(&path_it->second);
  if (file_path.empty()) {
    return std::nullopt;
  }
  return RgEventLine{
      .file_path = std::move(file_path),
      .line_number = static_cast<std::uint64_t>(ln_it->second.get_number()),
      .line_text = DecodeRgTextField(&lines_it->second),
      .is_match = is_match,
  };
}

void AppendGrepNotices(std::string& output, std::uint64_t effective_limit,
                       bool match_limit_reached, bool byte_truncated,
                       bool lines_truncated) {
  std::vector<std::string> notices;
  if (match_limit_reached) {
    notices.push_back(
        std::to_string(effective_limit) + " matches limit reached. Use limit=" +
        std::to_string(effective_limit * 2) + " for more, or refine pattern");
  }
  if (byte_truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (lines_truncated) {
    notices.push_back("Some lines truncated to " +
                      std::to_string(kGrepMaxLineLength) +
                      " chars. Use read tool to see full lines");
  }
  if (!notices.empty()) {
    output += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) output += ". ";
      output += notices[i];
    }
    output += "]";
  }
}

struct RgOutputBuffer {
  std::vector<std::string> output_lines{};
  std::size_t output_bytes{0};
  std::size_t output_line_count{0};
  bool lines_truncated{false};
  std::string last_file{};

  void PushLine(const std::string& file_path, std::uint64_t line_number,
                std::string line_text, bool is_match,
                const std::string& search_path, bool is_directory) {
    last_file = file_path;
    const std::string rel =
        FormatGrepPath(file_path, search_path, is_directory);
    if (!line_text.empty() && line_text.back() == '\n') {
      line_text.pop_back();
    }
    if (!line_text.empty() && line_text.back() == '\r') {
      line_text.pop_back();
    }
    const LineTruncation trunc = TruncateLine(line_text);
    if (trunc.was_truncated) {
      lines_truncated = true;
    }
    const std::string formatted =
        is_match
            ? (rel + ":" + std::to_string(line_number) + ": " + trunc.text)
            : (rel + "-" + std::to_string(line_number) + "- " + trunc.text);
    if (output_bytes == 0 || output_bytes - 1 <= kDefaultMaxBytes) {
      output_lines.push_back(formatted);
    }
    output_bytes += formatted.size() + 1;
    ++output_line_count;
  }
};

pike::Result<std::string> ParseRgJsonOutput(const std::string& stdout_data,
                                            const std::string& search_path,
                                            bool is_directory,
                                            std::uint64_t effective_limit,
                                            std::uint64_t context_value) {
  RgOutputBuffer buf;
  std::uint64_t match_count = 0;
  bool match_limit_reached = false;
  bool limit_hit = false;
  std::uint64_t trailing_context_end = 0;

  std::size_t pos = 0;
  while (pos < stdout_data.size()) {
    const std::size_t nl = stdout_data.find('\n', pos);
    const std::string_view line =
        nl == std::string::npos
            ? std::string_view{stdout_data}.substr(pos)
            : std::string_view{stdout_data}.substr(pos, nl - pos);
    pos = nl == std::string::npos ? stdout_data.size() : nl + 1;
    if (line.empty()) {
      continue;
    }
    auto parsed = ParseRgEventLine(line);
    if (!parsed.has_value()) {
      continue;
    }

    if (!limit_hit) {
      buf.PushLine(parsed->file_path, parsed->line_number, parsed->line_text,
                   parsed->is_match, search_path, is_directory);
      if (!parsed->is_match) {
        continue;
      }
      ++match_count;
      if (match_count >= effective_limit) {
        limit_hit = true;
        trailing_context_end = parsed->line_number + context_value;
      }
      continue;
    }

    const bool in_window = (parsed->file_path == buf.last_file &&
                            parsed->line_number <= trailing_context_end);
    if (in_window) {
      buf.PushLine(parsed->file_path, parsed->line_number, parsed->line_text,
                   false, search_path, is_directory);
    }
    if (parsed->is_match) {
      match_limit_reached = true;
    }
    if (match_limit_reached &&
        !(in_window && parsed->line_number < trailing_context_end)) {
      break;
    }
  }

  if (match_count == 0) {
    return std::string{"No matches found"};
  }

  std::string raw_output;
  for (std::size_t i = 0; i < buf.output_lines.size(); ++i) {
    if (i > 0) {
      raw_output.push_back('\n');
    }
    raw_output += buf.output_lines[i];
  }
  TruncationResult trunc = TruncateHead(
      raw_output, std::numeric_limits<std::size_t>::max(), kDefaultMaxBytes);
  trunc.total_lines = buf.output_line_count;
  trunc.total_bytes = buf.output_bytes > 0 ? buf.output_bytes - 1 : 0;

  std::string output = std::move(trunc.content);
  AppendGrepNotices(output, effective_limit, match_limit_reached,
                    trunc.truncated, buf.lines_truncated);
  return output;
}

std::string ToLowerCopy(std::string_view input) {
  std::string out{input};
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::vector<std::string> CollectFallbackGrepFiles(
    const GrepParams& params, const std::string& search_path, bool is_directory,
    const pike::CancelToken& cancel_token) {
  std::vector<std::string> files;
  if (!is_directory) {
    files.push_back(search_path);
    return files;
  }
  std::error_code ec;
  for (fs::recursive_directory_iterator it(search_path, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (cancel_token.IsCancelled()) {
      break;
    }
    if (it->path().filename() == ".git") {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec)) {
      continue;
    }
    if (params.glob.has_value() && !params.glob->empty()) {
      const std::string g = StripLeadingDotSlash(*params.glob);
      const std::string rel = RelativizePath(it->path().string(), search_path);
      const std::string target = g.find('/') != std::string::npos
                                     ? rel
                                     : it->path().filename().string();
      if (!MatchGlobSimple(g, target, /*ignore_case=*/false)) {
        continue;
      }
    }
    files.push_back(it->path().string());
  }
  std::sort(files.begin(), files.end());
  return files;
}

void EmitFallbackGrepContextWindow(const std::vector<std::string>& file_lines,
                                   const std::vector<std::size_t>& matched_idx,
                                   std::size_t ctx, const std::string& rel,
                                   std::vector<std::string>& output_lines,
                                   bool& lines_truncated) {
  std::vector<std::uint8_t> is_match_line(file_lines.size(), 0);
  std::vector<std::uint8_t> emit_line(file_lines.size(), 0);
  for (const std::size_t idx : matched_idx) {
    is_match_line[idx] = 1;
    const std::size_t start = idx > ctx ? idx - ctx : 0;
    const std::size_t end = std::min(file_lines.size() - 1, idx + ctx);
    for (std::size_t j = start; j <= end; ++j) {
      emit_line[j] = 1;
    }
  }
  for (std::size_t idx = 0; idx < file_lines.size(); ++idx) {
    if (emit_line[idx] == 0) {
      continue;
    }
    const LineTruncation trunc = TruncateLine(file_lines[idx]);
    if (trunc.was_truncated) {
      lines_truncated = true;
    }
    const std::string line_num = std::to_string(idx + 1);
    const char sep = is_match_line[idx] != 0 ? ':' : '-';
    output_lines.push_back(rel + sep + line_num + sep + " " + trunc.text);
  }
}

pike::Status ScanFallbackGrepFile(
    const GrepParams& params, const std::string& file_path,
    const std::string& search_path, bool is_directory,
    const std::string& needle, std::uint64_t effective_limit,
    const pike::CancelToken& cancel_token, std::uint64_t& match_count,
    bool& match_limit_reached, bool& lines_truncated,
    std::vector<std::string>& output_lines) {
  std::ifstream in(file_path, std::ios::binary);
  if (!in) {
    return pike::Ok();
  }
  std::vector<std::string> file_lines;
  std::string line;
  std::size_t line_check_counter = 0;
  while (std::getline(in, line)) {
    if ((++line_check_counter & 0xFFU) == 0U && cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    file_lines.push_back(std::move(line));
    line.clear();
  }
  const std::string rel = FormatGrepPath(file_path, search_path, is_directory);
  std::vector<std::size_t> matched_indices;
  for (std::size_t idx = 0; idx < file_lines.size(); ++idx) {
    if ((idx & 0xFFU) == 0U && cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    const bool matched =
        params.ignore_case
            ? (ToLowerCopy(file_lines[idx]).find(needle) != std::string::npos)
            : (file_lines[idx].find(needle) != std::string::npos);
    if (!matched) {
      continue;
    }
    if (match_count >= effective_limit) {
      match_limit_reached = true;
      break;
    }
    ++match_count;
    matched_indices.push_back(idx);
  }
  if (!matched_indices.empty()) {
    EmitFallbackGrepContextWindow(file_lines, matched_indices,
                                  static_cast<std::size_t>(params.context), rel,
                                  output_lines, lines_truncated);
  }
  return pike::Ok();
}

pike::Result<std::string> FallbackGrep(const GrepParams& params,
                                       const std::string& search_path,
                                       bool is_directory,
                                       const pike::CancelToken& cancel_token) {
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);
  const std::vector<std::string> files =
      CollectFallbackGrepFiles(params, search_path, is_directory, cancel_token);
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  const std::string needle =
      params.ignore_case ? ToLowerCopy(params.pattern) : params.pattern;

  std::vector<std::string> output_lines;
  std::uint64_t match_count = 0;
  bool match_limit_reached = false;
  bool lines_truncated = false;
  for (const std::string& file_path : files) {
    if (cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    PIKE_TRY(ScanFallbackGrepFile(params, file_path, search_path, is_directory,
                                  needle, effective_limit, cancel_token,
                                  match_count, match_limit_reached,
                                  lines_truncated, output_lines));
    if (match_limit_reached) {
      break;
    }
  }
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  if (match_count == 0) {
    return std::string{"No matches found"};
  }
  std::string raw;
  for (std::size_t i = 0; i < output_lines.size(); ++i) {
    if (i > 0) raw.push_back('\n');
    raw += output_lines[i];
  }
  TruncationResult trunc = TruncateHead(
      raw, std::numeric_limits<std::size_t>::max(), kDefaultMaxBytes);
  std::string out = std::move(trunc.content);
  AppendGrepNotices(out, effective_limit, match_limit_reached, trunc.truncated,
                    lines_truncated);
  return out;
}

pike::Result<std::string> FallbackFind(const FindParams& params,
                                       const std::string& search_path,
                                       const pike::CancelToken& cancel_token) {
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);
  std::string pat = params.pattern;
  while (pat.starts_with("./")) {
    pat.erase(0, 2);
  }
  const bool is_path_pattern = pat.find('/') != std::string::npos;
  const bool ignore_case = IsAllLowercase(pat);

  std::vector<std::string> results;
  bool limit_reached = false;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(search_path, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    if (it->path().filename() == ".git" ||
        it->path().filename() == "node_modules") {
      it.disable_recursion_pending();
      continue;
    }
    const std::string rel = RelativizePath(it->path().string(), search_path);
    const std::string target =
        is_path_pattern ? rel : it->path().filename().string();
    if (!MatchGlobSimple(pat, target, ignore_case)) {
      continue;
    }
    if (results.size() >= effective_limit) {
      limit_reached = true;
      break;
    }
    results.push_back(rel);
  }
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  if (results.empty()) {
    return std::string{"No files found matching pattern"};
  }
  std::string raw;
  for (std::size_t i = 0; i < results.size(); ++i) {
    if (i > 0) raw.push_back('\n');
    raw += results[i];
  }
  TruncationResult trunc = TruncateHead(
      raw, std::numeric_limits<std::size_t>::max(), kDefaultMaxBytes);
  std::string out = std::move(trunc.content);
  std::vector<std::string> notices;
  if (limit_reached) {
    notices.push_back(
        std::to_string(effective_limit) + " results limit reached. Use limit=" +
        std::to_string(effective_limit * 2) + " for more, or refine pattern");
  }
  if (trunc.truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (!notices.empty()) {
    out += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) out += ". ";
      out += notices[i];
    }
    out += "]";
  }
  return out;
}

}  // namespace

std::string FormatSize(std::size_t bytes) {
  if (bytes < 1024) {
    return std::to_string(bytes) + "B";
  }
  if (bytes < std::size_t{1024} * 1024) {
    return std::format("{:.1f}KB", static_cast<double>(bytes) / 1024.0);
  }
  return std::format("{:.1f}MB",
                     static_cast<double>(bytes) / (1024.0 * 1024.0));
}

TruncationResult TruncateHead(std::string_view content, std::size_t max_lines,
                              std::size_t max_bytes) {
  const std::size_t total_bytes = content.size();
  const std::vector<std::string_view> lines = SplitLinesForCounting(content);
  const std::size_t total_lines = lines.size();

  if (total_lines <= max_lines && total_bytes <= max_bytes) {
    return TruncationResult{
        .content = std::string{content},
        .truncated = false,
        .truncated_by = TruncatedBy::kNone,
        .total_lines = total_lines,
        .total_bytes = total_bytes,
        .output_lines = total_lines,
        .output_bytes = total_bytes,
        .last_line_partial = false,
        .first_line_exceeds_limit = false,
        .max_lines = max_lines,
        .max_bytes = max_bytes,
    };
  }

  if (!lines.empty() && lines[0].size() > max_bytes) {
    return TruncationResult{
        .content = {},
        .truncated = true,
        .truncated_by = TruncatedBy::kBytes,
        .total_lines = total_lines,
        .total_bytes = total_bytes,
        .output_lines = 0,
        .output_bytes = 0,
        .last_line_partial = false,
        .first_line_exceeds_limit = true,
        .max_lines = max_lines,
        .max_bytes = max_bytes,
    };
  }

  std::string out;
  std::size_t out_lines = 0;
  std::size_t out_bytes = 0;
  TruncatedBy by = TruncatedBy::kLines;
  for (std::size_t i = 0; i < lines.size() && i < max_lines; ++i) {
    const std::size_t line_bytes = lines[i].size() + (i > 0 ? 1 : 0);
    if (out_bytes + line_bytes > max_bytes) {
      by = TruncatedBy::kBytes;
      break;
    }
    if (i > 0) {
      out.push_back('\n');
    }
    out.append(lines[i].data(), lines[i].size());
    out_bytes += line_bytes;
    ++out_lines;
  }
  if (out_lines >= max_lines && out_bytes <= max_bytes) {
    by = TruncatedBy::kLines;
  }
  return TruncationResult{
      .content = std::move(out),
      .truncated = true,
      .truncated_by = by,
      .total_lines = total_lines,
      .total_bytes = total_bytes,
      .output_lines = out_lines,
      .output_bytes = out_bytes,
      .last_line_partial = false,
      .first_line_exceeds_limit = false,
      .max_lines = max_lines,
      .max_bytes = max_bytes,
  };
}

TruncationResult TruncateTail(std::string_view content, std::size_t max_lines,
                              std::size_t max_bytes) {
  const std::size_t total_bytes = content.size();
  const std::vector<std::string_view> lines = SplitLinesForCounting(content);
  const std::size_t total_lines = lines.size();

  if (total_lines <= max_lines && total_bytes <= max_bytes) {
    return TruncationResult{
        .content = std::string{content},
        .truncated = false,
        .truncated_by = TruncatedBy::kNone,
        .total_lines = total_lines,
        .total_bytes = total_bytes,
        .output_lines = total_lines,
        .output_bytes = total_bytes,
        .last_line_partial = false,
        .first_line_exceeds_limit = false,
        .max_lines = max_lines,
        .max_bytes = max_bytes,
    };
  }

  std::vector<std::string> collected;
  std::size_t out_bytes = 0;
  TruncatedBy by = TruncatedBy::kLines;
  bool last_line_partial = false;

  for (std::size_t rev = lines.size(); rev > 0 && collected.size() < max_lines;
       --rev) {
    const std::string_view line = lines[rev - 1];
    const std::size_t nl_cost = collected.empty() ? 0 : 1;
    const std::size_t line_bytes = line.size() + nl_cost;
    if (out_bytes + line_bytes > max_bytes) {
      by = TruncatedBy::kBytes;
      const bool all_blank =
          std::all_of(collected.begin(), collected.end(),
                      [](const std::string& l) { return IsBlankLine(l); });
      if (collected.empty() || (!IsBlankLine(line) && all_blank &&
                                out_bytes + nl_cost < max_bytes)) {
        const std::size_t remaining = max_bytes - out_bytes - nl_cost;
        std::string partial = TruncateUtf8FromEnd(line, remaining);
        out_bytes += partial.size() + nl_cost;
        collected.push_back(std::move(partial));
        last_line_partial = true;
      }
      break;
    }
    collected.emplace_back(line);
    out_bytes += line_bytes;
  }

  if (collected.size() >= max_lines && out_bytes <= max_bytes) {
    by = TruncatedBy::kLines;
  }
  std::reverse(collected.begin(), collected.end());
  std::string out;
  for (std::size_t i = 0; i < collected.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out += collected[i];
  }
  return TruncationResult{
      .content = std::move(out),
      .truncated = true,
      .truncated_by = by,
      .total_lines = total_lines,
      .total_bytes = total_bytes,
      .output_lines = collected.size(),
      .output_bytes = out_bytes,
      .last_line_partial = last_line_partial,
      .first_line_exceeds_limit = false,
      .max_lines = max_lines,
      .max_bytes = max_bytes,
  };
}

LineTruncation TruncateLine(std::string_view line, std::size_t max_chars) {
  if (line.size() <= max_chars) {
    return LineTruncation{.text = std::string{line}, .was_truncated = false};
  }
  // Cut cleanly at a UTF-8 codepoint boundary.
  std::size_t cut = max_chars;
  while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  std::string out{line.substr(0, cut)};
  out += "... [truncated]";
  return LineTruncation{.text = std::move(out), .was_truncated = true};
}

namespace {

constexpr std::size_t kMaxLsScanEntries = 32768;

std::string TrimAsciiWhitespace(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return std::string{sv};
}

std::string NormalizeLexicalPathStr(std::string_view raw) {
  std::string s = fs::path{raw}.lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

std::string CanonicalizeOrNormalizeRoot(std::string_view raw_root,
                                        std::string_view cwd) {
  if (raw_root.empty()) {
    return {};
  }
  std::string expanded{raw_root};
  if (expanded == "~" || expanded.starts_with("~/")) {
    const std::string home = ResolveHomeDir();
    if (!home.empty()) {
      expanded = home + expanded.substr(1);
    }
  }
  if (!expanded.empty() && expanded.front() != '/' && !cwd.empty()) {
    expanded = JoinPath(cwd, expanded);
  }
  char resolved[PATH_MAX];
  if (::realpath(expanded.c_str(), resolved) != nullptr) {
    return std::string{resolved};
  }
  return NormalizeLexicalPathStr(expanded);
}

bool IsSameOrSubpathStr(std::string_view candidate, std::string_view root) {
  const std::string cand_norm = NormalizeLexicalPathStr(candidate);
  const std::string root_norm = NormalizeLexicalPathStr(root);
  if (root_norm.empty() || root_norm == ".") {
    return false;
  }
  if (cand_norm == root_norm) {
    return true;
  }
  if (root_norm == "/") {
    return cand_norm.starts_with('/');
  }
  return cand_norm.size() > root_norm.size() &&
         cand_norm.starts_with(root_norm) && cand_norm[root_norm.size()] == '/';
}

void AugmentWorktreeGitProtectedPaths(pike::LinuxSandboxSpec& spec,
                                      std::string_view workspace_root) {
  if (workspace_root.empty()) {
    return;
  }
  std::error_code ec;
  const fs::path dot_git = fs::path{workspace_root} / ".git";
  if (!fs::is_regular_file(dot_git, ec)) {
    return;
  }
  std::ifstream in(dot_git, std::ios::binary);
  if (!in) {
    return;
  }
  std::string first_line;
  if (!std::getline(in, first_line)) {
    return;
  }
  constexpr std::string_view kPrefix = "gitdir:";
  if (!first_line.starts_with(kPrefix)) {
    return;
  }
  const std::string gitdir_raw =
      TrimAsciiWhitespace(std::string_view{first_line}.substr(kPrefix.size()));
  if (gitdir_raw.empty()) {
    return;
  }
  fs::path gitdir_path{gitdir_raw};
  if (gitdir_path.is_relative()) {
    gitdir_path = fs::path{workspace_root} / gitdir_path;
  }
  fs::path gitdir_canon = fs::weakly_canonical(gitdir_path, ec);
  if (ec || gitdir_canon.empty()) {
    gitdir_canon = gitdir_path.lexically_normal();
  }
  spec.protected_paths.push_back((gitdir_canon / "hooks").generic_string());
  spec.protected_paths.push_back((gitdir_canon / "config").generic_string());

  fs::path common_dir = gitdir_canon.parent_path().parent_path();
  const fs::path commondir_file = gitdir_canon / "commondir";
  if (fs::is_regular_file(commondir_file, ec)) {
    std::ifstream common_in(commondir_file, std::ios::binary);
    std::string common_line;
    if (common_in && std::getline(common_in, common_line)) {
      const std::string rel_common = TrimAsciiWhitespace(common_line);
      if (!rel_common.empty()) {
        fs::path cp{rel_common};
        if (cp.is_relative()) {
          cp = gitdir_canon / cp;
        }
        fs::path cp_canon = fs::weakly_canonical(cp, ec);
        common_dir =
            (!ec && !cp_canon.empty()) ? cp_canon : cp.lexically_normal();
      }
    }
  }
  if (!common_dir.empty()) {
    spec.protected_paths.push_back((common_dir / "hooks").generic_string());
    spec.protected_paths.push_back((common_dir / "config").generic_string());
  }
}

pike::LinuxSandboxSpec MakeReadOnlySubprocessSandbox(
    const pike::LinuxSandboxSpec& base, const std::string& tool_bin) {
  pike::LinuxSandboxSpec sb = base;
  sb.allow_network = false;
  if (!sb.workspace_root.empty()) {
    sb.readable_paths.push_back(sb.workspace_root);
    sb.workspace_root.clear();
  }
  for (const std::string& wp : sb.writable_paths) {
    if (!wp.empty()) {
      sb.readable_paths.push_back(wp);
    }
  }
  sb.writable_paths.clear();
  char canon_bin[PATH_MAX];
  if (::realpath(tool_bin.c_str(), canon_bin) != nullptr) {
    sb.readable_paths.emplace_back(canon_bin);
  } else {
    sb.readable_paths.push_back(tool_bin);
  }
  return sb;
}

struct FallbackAsyncState {
  pike::EventLoop* loop{nullptr};
  pike::OpId op{0};
  std::move_only_function<void(pike::Result<std::string>)> on_complete{};
  bool done{false};

  void Complete(pike::Result<std::string> res) {
    if (done) {
      return;
    }
    done = true;
    auto cb = std::move(on_complete);
    if (cb) {
      cb(std::move(res));
    }
    if (loop != nullptr && op != 0) {
      loop->Complete(op);
    }
  }
};

pike::Task<void> RunOffloadedSearchFallback(
    std::shared_ptr<FallbackAsyncState> state, pike::OffloadPool* pool,
    pike::CancelToken token,
    std::move_only_function<pike::Result<std::string>()> work) {
  pike::Result<std::string> res = co_await pool->Run(std::move(work), token);
  if (!res.has_value() && res.error().code == pike::ErrorCode::kCancelled) {
    state->Complete(
        pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
    co_return;
  }
  state->Complete(std::move(res));
}

pike::Status StepResolvePathComponent(std::string_view raw_path,
                                      std::string_view component,
                                      std::string& current,
                                      std::vector<std::string>& pending,
                                      bool& missing) {
  if (component.empty() || component == ".") {
    return pike::Ok();
  }
  if (component == "..") {
    if (missing && !pending.empty()) {
      pending.pop_back();
      if (pending.empty()) {
        missing = false;
      }
    } else {
      missing = false;
      current = ParentPath(current);
    }
    return pike::Ok();
  }
  if (missing) {
    pending.emplace_back(component);
    return pike::Ok();
  }

  const std::string next = JoinPath(current, component);
  struct stat st{};
  if (::lstat(next.c_str(), &st) == 0) {
    char resolved[PATH_MAX];
    if (::realpath(next.c_str(), resolved) != nullptr) {
      current = resolved;
      return pike::Ok();
    }
    if (S_ISLNK(st.st_mode)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "path '" + std::string{raw_path} +
                            "' contains a dangling or unresolvable symlink");
    }
    current = next;
    return pike::Ok();
  }
  if (errno == ENOENT) {
    missing = true;
    pending.emplace_back(component);
    return pike::Ok();
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "cannot resolve path '" + std::string{raw_path} +
                        "': " + std::strerror(errno));
}

}  // namespace

pike::Result<std::string> ResolveToolPath(std::string_view raw_path,
                                          std::string_view cwd) {
  std::string normalized = NormalizeUnicodeSpaces(raw_path);
  if (!normalized.empty() && normalized.front() == '@') {
    normalized.erase(0, 1);
  }
  if (normalized.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "path must not be empty");
  }

  // Expand `~` or `~/...`.
  if (normalized == "~" || normalized.starts_with("~/")) {
    const std::string home = ResolveHomeDir();
    if (!home.empty()) {
      normalized = home + normalized.substr(1);
    }
  }

  std::string current;
  if (normalized.starts_with('/')) {
    current = "/";
  } else {
    char resolved_cwd[PATH_MAX];
    const std::string cwd_str{cwd};
    if (!cwd_str.empty() &&
        ::realpath(cwd_str.c_str(), resolved_cwd) != nullptr) {
      current = resolved_cwd;
    } else {
      current = cwd_str;
    }
  }
  std::string_view rest = normalized;
  if (normalized.starts_with('/')) {
    const std::size_t first = normalized.find_first_not_of('/');
    rest = first == std::string::npos
               ? std::string_view{}
               : std::string_view{normalized}.substr(first);
  }

  std::vector<std::string> pending;
  bool missing = false;
  std::size_t pos = 0;
  while (pos <= rest.size()) {
    const std::size_t slash = rest.find('/', pos);
    const std::size_t end =
        slash == std::string_view::npos ? rest.size() : slash;
    const std::string_view component = rest.substr(pos, end - pos);
    pos = slash == std::string_view::npos ? rest.size() + 1 : slash + 1;
    PIKE_TRY(StepResolvePathComponent(raw_path, component, current, pending,
                                      missing));
  }

  for (const std::string& component : pending) {
    current = JoinPath(current, component);
  }
  return current;
}

pike::LinuxSandboxSpec BuildEffectiveToolSandboxSpec(
    const pike::LinuxSandboxSpec& configured,
    std::string_view pipeline_workspace_root, std::string_view artifacts_dir) {
  pike::LinuxSandboxSpec spec = configured;
  if (spec.workspace_root.empty() && spec.readable_paths.empty()) {
    spec.workspace_root = std::string{pipeline_workspace_root};
  }
  if (!artifacts_dir.empty()) {
    spec.writable_paths.emplace_back(artifacts_dir);
  }
  AugmentWorktreeGitProtectedPaths(spec, pipeline_workspace_root);
  return spec;
}

pike::Status AuthorizeSandboxReadPath(const pike::LinuxSandboxSpec& configured,
                                      std::string_view pipeline_workspace_root,
                                      std::string_view artifacts_dir,
                                      std::string_view resolved_path,
                                      std::string_view raw_display_path) {
  if (!configured.enabled) {
    return pike::Ok();
  }
  std::vector<std::string> allowed_roots;
  if (!configured.workspace_root.empty()) {
    allowed_roots.push_back(CanonicalizeOrNormalizeRoot(
        configured.workspace_root, pipeline_workspace_root));
  } else if (configured.readable_paths.empty() &&
             !pipeline_workspace_root.empty()) {
    allowed_roots.push_back(CanonicalizeOrNormalizeRoot(
        pipeline_workspace_root, pipeline_workspace_root));
  }
  for (const std::string& rp : configured.readable_paths) {
    if (!rp.empty()) {
      allowed_roots.push_back(
          CanonicalizeOrNormalizeRoot(rp, pipeline_workspace_root));
    }
  }
  for (const std::string& wp : configured.writable_paths) {
    if (!wp.empty()) {
      allowed_roots.push_back(
          CanonicalizeOrNormalizeRoot(wp, pipeline_workspace_root));
    }
  }
  if (!artifacts_dir.empty()) {
    allowed_roots.push_back(
        CanonicalizeOrNormalizeRoot(artifacts_dir, pipeline_workspace_root));
  }
  for (const std::string& root : allowed_roots) {
    if (IsSameOrSubpathStr(resolved_path, root)) {
      return pike::Ok();
    }
  }
  return pike::Fail(pike::ErrorCode::kPermissionDenied,
                    "sandbox policy denies read access to '" +
                        std::string{raw_display_path} +
                        "' (outside allowed readable paths)");
}

pike::Status AuthorizeSandboxAndProtectedWritePath(
    const pike::LinuxSandboxSpec& configured,
    std::string_view pipeline_workspace_root, std::string_view artifacts_dir,
    std::string_view resolved_path, std::string_view raw_display_path) {
  pike::LinuxSandboxSpec prot_spec = configured;
  if (prot_spec.workspace_root.empty()) {
    prot_spec.workspace_root = std::string{pipeline_workspace_root};
  }
  AugmentWorktreeGitProtectedPaths(prot_spec, pipeline_workspace_root);

  std::string cleaned_raw = NormalizeUnicodeSpaces(raw_display_path);
  if (!cleaned_raw.empty() && cleaned_raw.front() == '@') {
    cleaned_raw.erase(0, 1);
  }
  if (!cleaned_raw.empty()) {
    PIKE_TRY(pike::CheckProtectedPathWrite(prot_spec, cleaned_raw));
  }
  PIKE_TRY(pike::CheckProtectedPathWrite(prot_spec, resolved_path));

  if (!configured.enabled) {
    return pike::Ok();
  }
  std::vector<std::string> writable_roots;
  if (!configured.workspace_root.empty()) {
    writable_roots.push_back(CanonicalizeOrNormalizeRoot(
        configured.workspace_root, pipeline_workspace_root));
  } else if (configured.readable_paths.empty() &&
             !pipeline_workspace_root.empty()) {
    writable_roots.push_back(CanonicalizeOrNormalizeRoot(
        pipeline_workspace_root, pipeline_workspace_root));
  }
  for (const std::string& wp : configured.writable_paths) {
    if (!wp.empty()) {
      writable_roots.push_back(
          CanonicalizeOrNormalizeRoot(wp, pipeline_workspace_root));
    }
  }
  if (!artifacts_dir.empty()) {
    writable_roots.push_back(
        CanonicalizeOrNormalizeRoot(artifacts_dir, pipeline_workspace_root));
  }
  for (const std::string& root : writable_roots) {
    if (IsSameOrSubpathStr(resolved_path, root)) {
      return pike::Ok();
    }
  }
  return pike::Fail(pike::ErrorCode::kPermissionDenied,
                    "sandbox policy denies write access to '" +
                        std::string{raw_display_path} +
                        "' (outside allowed writable paths)");
}

pike::Result<std::string> ExecuteLs(const std::string& resolved_dir,
                                    std::uint64_t limit) {
  struct stat st{};
  if (::stat(resolved_dir.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Path not found: " + resolved_dir);
  }
  if (!S_ISDIR(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Not a directory: " + resolved_dir);
  }

  DIR* dir = ::opendir(resolved_dir.c_str());
  if (dir == nullptr) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "Cannot read directory: " + std::string{std::strerror(errno)});
  }

  const std::uint64_t effective_limit = std::max<std::uint64_t>(1, limit);
  const std::size_t scan_cap = std::max<std::size_t>(
      kMaxLsScanEntries, effective_limit < kMaxLsScanEntries
                             ? kMaxLsScanEntries
                             : static_cast<std::size_t>(std::min<std::uint64_t>(
                                   effective_limit + 1, 131072)));
  std::vector<std::string> entries;
  bool scan_cap_reached = false;
  while (struct dirent* ent = ::readdir(dir)) {
    const std::string_view name{ent->d_name};
    if (name == "." || name == "..") {
      continue;
    }
    if (entries.size() >= scan_cap) {
      scan_cap_reached = true;
      break;
    }
    entries.emplace_back(name);
  }
  ::closedir(dir);

  std::sort(entries.begin(), entries.end(), CaseInsensitiveLess);

  std::vector<std::string> results;
  bool entry_limit_reached = scan_cap_reached;
  for (const std::string& entry : entries) {
    if (results.size() >= effective_limit) {
      entry_limit_reached = true;
      break;
    }
    const std::string full = JoinPath(resolved_dir, entry);
    struct stat est{};
    if (::stat(full.c_str(), &est) != 0) {
      continue;  // Skip entries we cannot stat.
    }
    results.push_back(S_ISDIR(est.st_mode) ? (entry + "/") : entry);
  }

  if (results.empty()) {
    return std::string{"(empty directory)"};
  }

  std::string raw;
  for (std::size_t i = 0; i < results.size(); ++i) {
    if (i > 0) raw.push_back('\n');
    raw += results[i];
  }
  TruncationResult trunc = TruncateHead(
      raw, std::numeric_limits<std::size_t>::max(), kDefaultMaxBytes);
  std::string output = std::move(trunc.content);
  std::vector<std::string> notices;
  if (entry_limit_reached) {
    notices.push_back(std::to_string(effective_limit) +
                      " entries limit reached. Use limit=" +
                      std::to_string(effective_limit * 2) + " for more");
  }
  if (trunc.truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (!notices.empty()) {
    output += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) output += ". ";
      output += notices[i];
    }
    output += "]";
  }
  return output;
}

pike::AsyncOp StartGrep(
    pike::EventLoop& loop, pike::ProcDriver& procs, const GrepParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool, const pike::LinuxSandboxSpec* sandbox) {
  struct stat st{};
  if (::stat(search_path.c_str(), &st) != 0) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kNotFound,
                             "Path not found: " + search_path));
    }
    return {};
  }
  const bool is_directory = S_ISDIR(st.st_mode);
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);

  const std::optional<std::string> rg_path = FindExecutableInPath("rg");
  if (!rg_path.has_value()) {
    if (offload_pool == nullptr) {
      if (on_complete) {
        on_complete(FallbackGrep(params, search_path, is_directory,
                                 pike::CancelToken{}));
      }
      return {};
    }
    const pike::OpId op = loop.CreateOp();
    auto state = std::make_shared<FallbackAsyncState>();
    state->loop = &loop;
    state->op = op;
    state->on_complete = std::move(on_complete);
    auto cancel_src = std::make_shared<pike::CancelSource>();
    const pike::CancelToken tok = cancel_src->Token();
    GrepParams params_copy = params;
    std::string path_copy = search_path;
    auto task_op = std::make_shared<pike::AsyncOp>(pike::StartTask(
        loop, RunOffloadedSearchFallback(
                  state, offload_pool, tok,
                  [params_copy = std::move(params_copy),
                   path_copy = std::move(path_copy), is_directory, tok]() {
                    return FallbackGrep(params_copy, path_copy, is_directory,
                                        tok);
                  })));
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [state, cancel_src, task_op]() {
              cancel_src->Cancel();
              task_op->Cancel();
              state->Complete(
                  pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
            },
    };
  }

  std::vector<std::string> argv{*rg_path,        "--no-config",   "--json",
                                "--line-number", "--color=never", "--hidden"};
  if (params.ignore_case) {
    argv.push_back("--ignore-case");
  }
  if (params.literal) {
    argv.push_back("--fixed-strings");
  }
  if (params.glob.has_value() && !params.glob->empty()) {
    argv.push_back("--glob");
    argv.push_back(StripLeadingDotSlash(*params.glob));
  }
  if (params.context > 0) {
    argv.push_back("--context");
    argv.push_back(std::to_string(params.context));
  }
  argv.push_back("--");
  argv.push_back(params.pattern);
  argv.push_back(is_directory ? "." : search_path);

  pike::ProcDriver::SpawnConfig spawn_cfg{};
  // Allow enough JSON event output to parse matches before head truncation.
  spawn_cfg.max_output_bytes = std::size_t{4} << 20;
  if (is_directory) {
    spawn_cfg.working_directory = search_path;
  }
  if (sandbox != nullptr && sandbox->enabled) {
    spawn_cfg.sandbox = MakeReadOnlySubprocessSandbox(*sandbox, *rg_path);
  }

  auto cb_ptr = std::make_shared<
      std::move_only_function<void(pike::Result<std::string>)>>(
      std::move(on_complete));
  auto spawned = procs.Spawn(
      std::move(argv), std::move(spawn_cfg), {},
      [cb_ptr, search_path, is_directory, effective_limit,
       context_value = params.context](
          pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        if (!*cb_ptr) {
          return;
        }
        auto cb = std::move(*cb_ptr);
        if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
          cb(std::unexpected(outcome.SpawnError("grep failed to spawn rg")));
          return;
        }
        if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
          cb(pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
          return;
        }
        if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
          cb(pike::Fail(pike::ErrorCode::kTimeout, "grep timed out"));
          return;
        }
        if (outcome.reason != pike::ProcDriver::ExitReason::kExited ||
            (outcome.exit_code != 0 && outcome.exit_code != 1)) {
          std::string msg = outcome.stderr_data;
          while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' ||
                                  msg.back() == ' ')) {
            msg.pop_back();
          }
          if (msg.empty()) {
            msg =
                "ripgrep exited with code " + std::to_string(outcome.exit_code);
          }
          cb(pike::Fail(pike::ErrorCode::kToolExecutionFailed, std::move(msg)));
          return;
        }
        cb(ParseRgJsonOutput(outcome.stdout_data, search_path, is_directory,
                             effective_limit, context_value));
      });
  if (!spawned.has_value()) {
    if (*cb_ptr) {
      (*cb_ptr)(std::unexpected(spawned.error()));
    }
    return {};
  }
  const pike::OpId op = *spawned;
  return pike::AsyncOp{
      .op = op,
      .cancel = [&procs, op]() { (void)procs.Cancel(op); },
  };
}

namespace {

bool IsInsideGitRepo(const std::string& search_path) {
  for (std::string cur = search_path;;) {
    struct stat git_st{};
    if (::stat((cur + "/.git").c_str(), &git_st) == 0) {
      return true;
    }
    const std::string parent = ParentPath(cur);
    if (parent == cur) {
      return false;
    }
    cur = parent;
  }
}

std::vector<std::string> BuildFdArgv(const std::string& fd_path,
                                     const FindParams& params,
                                     const std::string& search_path,
                                     std::uint64_t effective_limit) {
  std::vector<std::string> argv{fd_path, "--color=never", "--hidden"};
  if (!IsInsideGitRepo(search_path)) {
    argv.push_back("--no-require-git");
  }

  std::string effective_pattern = params.pattern;
  while (effective_pattern.starts_with("./")) {
    effective_pattern.erase(0, 2);
  }
  const bool is_path_pattern = effective_pattern.find('/') != std::string::npos;
  const bool ignore_case = IsAllLowercase(effective_pattern);
  const bool is_relative_path =
      is_path_pattern && !effective_pattern.starts_with('/');

  argv.push_back("--glob");
  argv.push_back("--max-results");
  argv.push_back(std::to_string(effective_limit + 1));
  if (is_path_pattern) {
    argv.push_back("--full-path");
  }
  if (is_relative_path) {
    effective_pattern = EscapeFdGlob(search_path) + "/" + effective_pattern;
    if (ignore_case) {
      argv.push_back("--ignore-case");
    }
  }
  argv.push_back("--");
  argv.push_back(effective_pattern);
  argv.push_back(search_path);
  return argv;
}

pike::Result<std::string> FormatFdOutcome(
    const pike::ProcDriver::Outcome& outcome, const std::string& search_path,
    std::uint64_t effective_limit) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return std::unexpected(outcome.SpawnError("find failed to spawn fd"));
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return pike::Fail(pike::ErrorCode::kTimeout, "find timed out");
  }

  std::vector<std::string> results;
  bool limit_reached = false;
  std::size_t pos = 0;
  while (pos < outcome.stdout_data.size()) {
    const std::size_t nl = outcome.stdout_data.find('\n', pos);
    std::string line = nl == std::string::npos
                           ? outcome.stdout_data.substr(pos)
                           : outcome.stdout_data.substr(pos, nl - pos);
    pos = nl == std::string::npos ? outcome.stdout_data.size() : nl + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    if (results.size() >= effective_limit) {
      limit_reached = true;
      break;
    }
    results.push_back(RelativizePath(line, search_path));
  }

  if ((outcome.reason != pike::ProcDriver::ExitReason::kExited ||
       outcome.exit_code != 0) &&
      results.empty()) {
    std::string msg = outcome.stderr_data;
    while (!msg.empty() &&
           (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
      msg.pop_back();
    }
    if (msg.empty()) {
      msg = "fd exited with code " + std::to_string(outcome.exit_code);
    }
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed, std::move(msg));
  }

  if (results.empty()) {
    return std::string{"No files found matching pattern"};
  }

  std::string raw;
  for (std::size_t i = 0; i < results.size(); ++i) {
    if (i > 0) raw.push_back('\n');
    raw += results[i];
  }
  TruncationResult trunc = TruncateHead(
      raw, std::numeric_limits<std::size_t>::max(), kDefaultMaxBytes);
  std::string output = std::move(trunc.content);
  std::vector<std::string> notices;
  if (limit_reached) {
    notices.push_back(
        std::to_string(effective_limit) + " results limit reached. Use limit=" +
        std::to_string(effective_limit * 2) + " for more, or refine pattern");
  }
  if (trunc.truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (!notices.empty()) {
    output += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) output += ". ";
      output += notices[i];
    }
    output += "]";
  }
  return output;
}

}  // namespace

pike::AsyncOp StartFind(
    pike::EventLoop& loop, pike::ProcDriver& procs, const FindParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool, const pike::LinuxSandboxSpec* sandbox) {
  struct stat st{};
  if (::stat(search_path.c_str(), &st) != 0) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kNotFound,
                             "Path not found: " + search_path));
    }
    return {};
  }
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);

  const std::optional<std::string> fd_path = FindExecutableInPath("fd");
  if (!fd_path.has_value()) {
    if (offload_pool == nullptr) {
      if (on_complete) {
        on_complete(FallbackFind(params, search_path, pike::CancelToken{}));
      }
      return {};
    }
    const pike::OpId op = loop.CreateOp();
    auto state = std::make_shared<FallbackAsyncState>();
    state->loop = &loop;
    state->op = op;
    state->on_complete = std::move(on_complete);
    auto cancel_src = std::make_shared<pike::CancelSource>();
    const pike::CancelToken tok = cancel_src->Token();
    FindParams params_copy = params;
    std::string path_copy = search_path;
    auto task_op = std::make_shared<pike::AsyncOp>(pike::StartTask(
        loop, RunOffloadedSearchFallback(
                  state, offload_pool, tok,
                  [params_copy = std::move(params_copy),
                   path_copy = std::move(path_copy), tok]() {
                    return FallbackFind(params_copy, path_copy, tok);
                  })));
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [state, cancel_src, task_op]() {
              cancel_src->Cancel();
              task_op->Cancel();
              state->Complete(
                  pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
            },
    };
  }

  std::vector<std::string> argv =
      BuildFdArgv(*fd_path, params, search_path, effective_limit);
  pike::ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.max_output_bytes = std::size_t{4} << 20;
  if (sandbox != nullptr && sandbox->enabled) {
    spawn_cfg.sandbox = MakeReadOnlySubprocessSandbox(*sandbox, *fd_path);
  }

  auto cb_ptr = std::make_shared<
      std::move_only_function<void(pike::Result<std::string>)>>(
      std::move(on_complete));
  auto spawned =
      procs.Spawn(std::move(argv), std::move(spawn_cfg), {},
                  [cb_ptr, search_path, effective_limit](
                      pike::OpId, const pike::ProcDriver::Outcome& outcome) {
                    if (!*cb_ptr) {
                      return;
                    }
                    auto cb = std::move(*cb_ptr);
                    cb(FormatFdOutcome(outcome, search_path, effective_limit));
                  });
  if (!spawned.has_value()) {
    if (*cb_ptr) {
      (*cb_ptr)(std::unexpected(spawned.error()));
    }
    return {};
  }
  const pike::OpId op = *spawned;
  return pike::AsyncOp{
      .op = op,
      .cancel = [&procs, op]() { (void)procs.Cancel(op); },
  };
}

}  // namespace pike::tools::detail
