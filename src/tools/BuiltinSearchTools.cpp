#include "BuiltinSearchTools.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kDefaultMaxBytes = std::size_t{50} * 1024U;
constexpr std::size_t kGrepMaxLineLength = 500U;
constexpr std::size_t kMaxLsScanEntries = 32768U;

using SearchCallback = std::move_only_function<void(pike::Result<std::string>)>;

std::string FormatSize(std::size_t bytes) {
  if (bytes < 1024U) {
    return std::to_string(bytes) + "B";
  }
  if (bytes < std::size_t{1024} * 1024U) {
    return pike::FormatFixed1(static_cast<double>(bytes) / 1024.0) + "KB";
  }
  return pike::FormatFixed1(static_cast<double>(bytes) / (1024.0 * 1024.0)) +
         "MB";
}

std::string JoinAndTruncateBytes(std::span<const std::string> lines,
                                 std::size_t max_bytes, bool& truncated) {
  truncated = false;
  if (lines.empty()) {
    return {};
  }
  if (lines[0].size() > max_bytes) {
    truncated = true;
    return {};
  }
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::size_t add = lines[i].size() + (i > 0 ? 1U : 0U);
    if (out.size() + add > max_bytes) {
      truncated = true;
      break;
    }
    if (i > 0) {
      out.push_back('\n');
    }
    out.append(lines[i]);
  }
  return out;
}

void AppendNotices(std::string& output, std::span<const std::string> notices) {
  if (notices.empty()) {
    return;
  }
  output += "\n\n[";
  for (std::size_t i = 0; i < notices.size(); ++i) {
    if (i > 0) {
      output += ". ";
    }
    output += notices[i];
  }
  output += "]";
}

std::string TruncateGrepLine(std::string_view line, bool& any_truncated) {
  if (line.size() <= kGrepMaxLineLength) {
    return std::string{line};
  }
  any_truncated = true;
  std::string out{
      line.substr(0, pike::utf8::SafeCutHead(line, kGrepMaxLineLength))};
  out += "... [truncated]";
  return out;
}

std::string JoinPath(std::string_view parent, std::string_view child) {
  return parent == "/" ? ("/" + std::string{child})
                       : (std::string{parent} + "/" + std::string{child});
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
      std::string candidate{dir};
      if (candidate.back() != '/') {
        candidate.push_back('/');
      }
      candidate.append(name);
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

bool CaseInsensitiveLess(std::string_view a, std::string_view b) noexcept {
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    const char ca = pike::ToLowerAsciiChar(a[i]);
    const char cb = pike::ToLowerAsciiChar(b[i]);
    if (ca != cb) {
      return ca < cb;
    }
  }
  return a.size() != b.size() ? a.size() < b.size() : a < b;
}

std::string StripLeadingDotSlash(std::string_view glob) {
  std::string_view out = glob;
  const bool negated = !out.empty() && out.front() == '!';
  if (negated) {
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

bool IsAllLowercase(std::string_view s) noexcept {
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

// Simple glob matching supporting `*`, `**`, `?` for C++ fallback.
bool MatchGlobSimple(std::string_view pattern, std::string_view text,
                     bool ignore_case) {
  auto eq = [ignore_case](char a, char b) noexcept {
    return ignore_case
               ? (pike::ToLowerAsciiChar(a) == pike::ToLowerAsciiChar(b))
               : (a == b);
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
        std::uint8_t seen = 0;
        for (std::size_t j = 0; j <= tlen; ++j) {
          seen = (seen != 0 || prev[j] != 0) ? 1 : 0;
          curr[j] = seen;
        }
      } else {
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

std::string DecodeRgTextField(pike::json::View obj) {
  if (!obj.IsObject()) {
    return {};
  }
  if (const auto text = obj.GetString("text"); text.has_value()) {
    return std::string{*text};
  }
  if (const auto bytes = obj.GetString("bytes"); bytes.has_value()) {
    if (auto decoded = pike::Base64Decode(*bytes); decoded.has_value()) {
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
  auto doc = pike::json::ParseDoc(line);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  const auto ev_type = root.GetString("type");
  if (!ev_type.has_value()) {
    return std::nullopt;
  }
  const bool is_match = (*ev_type == "match");
  if (!is_match && *ev_type != "context") {
    return std::nullopt;
  }
  const pike::json::View data = root.Find("data");
  if (!data.IsObject()) {
    return std::nullopt;
  }
  const pike::json::View path = data.Find("path");
  const pike::json::View ln = data.Find("line_number");
  const pike::json::View lines = data.Find("lines");
  if (!path || !ln.IsNumber() || !lines) {
    return std::nullopt;
  }
  const auto line_num = ln.AsUint64();
  const std::uint64_t line_number =
      line_num.has_value()
          ? *line_num
          : static_cast<std::uint64_t>(ln.AsDouble().value_or(0.0));
  std::string file_path = DecodeRgTextField(path);
  if (file_path.empty()) {
    return std::nullopt;
  }
  return RgEventLine{
      .file_path = std::move(file_path),
      .line_number = line_number,
      .line_text = DecodeRgTextField(lines),
      .is_match = is_match,
  };
}

std::string FinalizeGrepOutput(std::span<const std::string> output_lines,
                               std::uint64_t effective_limit,
                               bool match_limit_reached, bool lines_truncated) {
  bool byte_truncated = false;
  std::string output =
      JoinAndTruncateBytes(output_lines, kDefaultMaxBytes, byte_truncated);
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
  AppendNotices(output, notices);
  return output;
}

std::string FinalizeFindOutput(std::span<const std::string> results,
                               std::uint64_t effective_limit,
                               bool limit_reached) {
  if (results.empty()) {
    return std::string{"No files found matching pattern"};
  }
  bool byte_truncated = false;
  std::string output =
      JoinAndTruncateBytes(results, kDefaultMaxBytes, byte_truncated);
  std::vector<std::string> notices;
  if (limit_reached) {
    notices.push_back(
        std::to_string(effective_limit) + " results limit reached. Use limit=" +
        std::to_string(effective_limit * 2) + " for more, or refine pattern");
  }
  if (byte_truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  AppendNotices(output, notices);
  return output;
}

pike::Result<std::string> ParseRgJsonOutput(const std::string& stdout_data,
                                            const std::string& search_path,
                                            bool is_directory,
                                            std::uint64_t effective_limit,
                                            std::uint64_t context_value) {
  std::vector<std::string> output_lines;
  std::size_t output_bytes = 0;
  bool lines_truncated = false;
  std::string last_file;
  auto push_line = [&](const std::string& file_path, std::uint64_t line_number,
                       std::string line_text, bool is_match) {
    last_file = file_path;
    const std::string rel =
        FormatGrepPath(file_path, search_path, is_directory);
    if (!line_text.empty() && line_text.back() == '\n') {
      line_text.pop_back();
    }
    if (!line_text.empty() && line_text.back() == '\r') {
      line_text.pop_back();
    }
    const std::string text = TruncateGrepLine(line_text, lines_truncated);
    const char sep = is_match ? ':' : '-';
    std::string formatted =
        rel + sep + std::to_string(line_number) + sep + " " + text;
    if (output_bytes == 0 || output_bytes - 1 <= kDefaultMaxBytes) {
      output_lines.push_back(std::move(formatted));
      output_bytes += output_lines.back().size() + 1;
    } else {
      output_bytes += formatted.size() + 1;
    }
  };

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
      push_line(parsed->file_path, parsed->line_number,
                std::move(parsed->line_text), parsed->is_match);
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
    const bool in_window = (parsed->file_path == last_file &&
                            parsed->line_number <= trailing_context_end);
    if (in_window) {
      push_line(parsed->file_path, parsed->line_number,
                std::move(parsed->line_text), false);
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
  return FinalizeGrepOutput(output_lines, effective_limit, match_limit_reached,
                            lines_truncated);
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

  std::vector<std::size_t> matched_indices;
  for (std::size_t idx = 0; idx < file_lines.size(); ++idx) {
    if ((idx & 0xFFU) == 0U && cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    const bool matched =
        params.ignore_case
            ? (pike::ToLowerAscii(file_lines[idx]).find(needle) !=
               std::string::npos)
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
    const std::string rel =
        FormatGrepPath(file_path, search_path, is_directory);
    const auto ctx = static_cast<std::size_t>(params.context);
    std::vector<std::uint8_t> is_match_line(file_lines.size(), 0);
    std::vector<std::uint8_t> emit_line(file_lines.size(), 0);
    for (const std::size_t idx : matched_indices) {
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
      const char sep = is_match_line[idx] != 0 ? ':' : '-';
      output_lines.push_back(
          rel + sep + std::to_string(idx + 1) + sep + " " +
          TruncateGrepLine(file_lines[idx], lines_truncated));
    }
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
      params.ignore_case ? pike::ToLowerAscii(params.pattern) : params.pattern;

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
  return FinalizeGrepOutput(output_lines, effective_limit, match_limit_reached,
                            lines_truncated);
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
  return FinalizeFindOutput(results, effective_limit, limit_reached);
}

struct FallbackAsyncState {
  pike::EventLoop* loop{nullptr};
  pike::OpId op{0};
  SearchCallback on_complete{};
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

template <typename WorkFactory>
pike::AsyncOp StartOffloadedFallback(pike::EventLoop& loop,
                                     pike::OffloadPool* offload_pool,
                                     SearchCallback on_complete,
                                     WorkFactory make_work) {
  if (offload_pool == nullptr) {
    if (on_complete) {
      on_complete(make_work(pike::CancelToken{}));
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
  auto task_op = std::make_shared<pike::AsyncOp>(pike::StartTask(
      loop,
      RunOffloadedSearchFallback(state, offload_pool, tok,
                                 [make_work = std::move(make_work),
                                  tok]() mutable { return make_work(tok); })));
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

std::optional<pike::Error> CheckCommonProcError(
    const pike::ProcDriver::Outcome& outcome, std::string_view tool_name,
    std::string_view exe_name) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return outcome.SpawnError(std::string{tool_name} + " failed to spawn " +
                              std::string{exe_name});
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return pike::MakeError(pike::ErrorCode::kTimeout,
                           std::string{tool_name} + " timed out");
  }
  return std::nullopt;
}

std::string FormatProcStderrFallback(const pike::ProcDriver::Outcome& outcome,
                                     std::string_view exe_label) {
  std::string_view msg = outcome.stderr_data;
  while (!msg.empty() &&
         (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
    msg.remove_suffix(1);
  }
  return msg.empty() ? (std::string{exe_label} + " exited with code " +
                        std::to_string(outcome.exit_code))
                     : std::string{msg};
}

template <typename Handler>
pike::AsyncOp SpawnSearchProc(pike::ProcDriver& procs,
                              std::vector<std::string> argv,
                              pike::ProcDriver::SpawnConfig spawn_cfg,
                              SearchCallback on_complete, Handler on_outcome) {
  auto cb_ptr = std::make_shared<SearchCallback>(std::move(on_complete));
  auto spawned = procs.Spawn(
      std::move(argv), std::move(spawn_cfg), {},
      [cb_ptr, on_outcome = std::move(on_outcome)](
          pike::OpId, const pike::ProcDriver::Outcome& outcome) mutable {
        if (!*cb_ptr) {
          return;
        }
        auto cb = std::move(*cb_ptr);
        cb(on_outcome(outcome));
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

bool IsInsideGitRepo(const std::string& search_path) {
  for (std::string cur = search_path;;) {
    struct stat git_st{};
    if (::stat((cur + "/.git").c_str(), &git_st) == 0) {
      return true;
    }
    const std::string parent = pike::DirectoryOfPath(cur);
    if (parent == cur || parent == ".") {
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
  if (auto err = CheckCommonProcError(outcome, "find", "fd"); err.has_value()) {
    return std::unexpected(std::move(*err));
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
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      FormatProcStderrFallback(outcome, "fd"));
  }
  return FinalizeFindOutput(results, effective_limit, limit_reached);
}

}  // namespace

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
      continue;
    }
    results.push_back(S_ISDIR(est.st_mode) ? (entry + "/") : entry);
  }

  if (results.empty()) {
    return std::string{"(empty directory)"};
  }

  bool byte_truncated = false;
  std::string output =
      JoinAndTruncateBytes(results, kDefaultMaxBytes, byte_truncated);
  std::vector<std::string> notices;
  if (entry_limit_reached) {
    notices.push_back(std::to_string(effective_limit) +
                      " entries limit reached. Use limit=" +
                      std::to_string(effective_limit * 2) + " for more");
  }
  if (byte_truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  AppendNotices(output, notices);
  return output;
}

pike::AsyncOp StartGrep(pike::EventLoop& loop, pike::ProcDriver& procs,
                        const GrepParams& params,
                        const std::string& search_path,
                        SearchCallback on_complete,
                        pike::OffloadPool* offload_pool) {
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
    return StartOffloadedFallback(
        loop, offload_pool, std::move(on_complete),
        [params_copy = params, path_copy = search_path,
         is_directory](const pike::CancelToken& tok) {
          return FallbackGrep(params_copy, path_copy, is_directory, tok);
        });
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
  spawn_cfg.max_output_bytes = std::size_t{4} << 20;
  if (is_directory) {
    spawn_cfg.working_directory = search_path;
  }

  return SpawnSearchProc(
      procs, std::move(argv), std::move(spawn_cfg), std::move(on_complete),
      [search_path, is_directory, effective_limit,
       context_value = params.context](const pike::ProcDriver::Outcome& outcome)
          -> pike::Result<std::string> {
        if (auto err = CheckCommonProcError(outcome, "grep", "rg");
            err.has_value()) {
          return std::unexpected(std::move(*err));
        }
        if (outcome.reason != pike::ProcDriver::ExitReason::kExited ||
            (outcome.exit_code != 0 && outcome.exit_code != 1)) {
          return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                            FormatProcStderrFallback(outcome, "ripgrep"));
        }
        return ParseRgJsonOutput(outcome.stdout_data, search_path, is_directory,
                                 effective_limit, context_value);
      });
}

pike::AsyncOp StartFind(pike::EventLoop& loop, pike::ProcDriver& procs,
                        const FindParams& params,
                        const std::string& search_path,
                        SearchCallback on_complete,
                        pike::OffloadPool* offload_pool) {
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
    return StartOffloadedFallback(
        loop, offload_pool, std::move(on_complete),
        [params_copy = params,
         path_copy = search_path](const pike::CancelToken& tok) {
          return FallbackFind(params_copy, path_copy, tok);
        });
  }

  pike::ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.max_output_bytes = std::size_t{4} << 20;
  return SpawnSearchProc(
      procs, BuildFdArgv(*fd_path, params, search_path, effective_limit),
      std::move(spawn_cfg), std::move(on_complete),
      [search_path, effective_limit](const pike::ProcDriver::Outcome& outcome) {
        return FormatFdOutcome(outcome, search_path, effective_limit);
      });
}

}  // namespace pike::tools::detail
