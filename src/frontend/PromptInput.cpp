#include "pike/frontend/PromptInput.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::frontend {
namespace {

void AppendLineBreak(std::string& text) {
  if (!text.empty() && text.back() != '\n') text.push_back('\n');
}

}  // namespace

bool HasFileArguments(std::span<const std::string> positionals) {
  return std::ranges::any_of(
      positionals, [](const auto& arg) { return arg.starts_with('@'); });
}

Result<PromptInput> BuildPromptInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content,
                                     CancelToken token) {
  std::vector<std::string> messages, file_paths;
  for (const auto& pos : positionals) {
    if (!pike::HasNonWhitespace(pos)) continue;
    if (pos.front() == '@') {
      if (pos.size() == 1) {
        return Fail(ErrorCode::kInvalidArgument,
                    "empty @file argument; expected @path");
      }
      file_paths.push_back(pos.substr(1));
    } else {
      messages.push_back(pos);
    }
  }

  PromptInput built;
  std::string first_prompt;
  if (const auto s = pike::TrimAscii(stdin_content); !s.empty()) {
    first_prompt.append(s);
    AppendLineBreak(first_prompt);
  }

  for (const auto& path : file_paths) {
    if (token.IsCancelled())
      return Fail(ErrorCode::kCancelled, "prompt cancelled");
    const std::string resolved_path = pike::config::ResolvePath(path);
    auto content = pike::ReadFileToString(resolved_path);
    if (!content) {
      return Fail(ErrorCode::kIoError, "cannot read @file '" + path +
                                           "': " + content.error().message);
    }
    if (token.IsCancelled())
      return Fail(ErrorCode::kCancelled, "prompt cancelled");
    if (content->empty()) continue;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(content->data()),
        content->size());
    if (const auto mime = pike::DetectSupportedMediaMimeType(bytes)) {
      const std::string filename =
          std::filesystem::path{resolved_path}.filename().string();
      built.initial_attachments.push_back(pike::AttachmentInput{
          .path = resolved_path,
          .mime_type = mime,
          .filename = filename.empty() ? path : filename,
      });
      if (*mime == "application/pdf") {
        const auto pages = pike::EstimatePdfPageCount(bytes);
        first_prompt += pike::StrCat(
            {"<file name=\"", path, "\">",
             pages ? pike::StrCat({"[PDF pages: ", std::to_string(*pages), "]"})
                   : std::string{"[PDF attachment]"},
             "</file>\n"});
      } else {
        const auto dims = pike::ParseImageDimensions(bytes, *mime);
        first_prompt += pike::StrCat(
            {"<file name=\"", path, "\">",
             dims ? pike::StrCat(
                        {"[Image dimensions: ", std::to_string(dims->width),
                         "x", std::to_string(dims->height), "]"})
                  : std::string{},
             "</file>\n"});
      }
      continue;
    }
    first_prompt += pike::StrCat(
        {"<file name=\"", path, "\">\n", pike::StripUtf8BomView(*content)});
    AppendLineBreak(first_prompt);
    first_prompt += "</file>\n";
  }

  if (!messages.empty()) {
    AppendLineBreak(first_prompt);
    first_prompt += messages.front();
    built.prompts.push_back(std::move(first_prompt));
    for (std::size_t i = 1; i < messages.size(); ++i) {
      built.prompts.push_back(std::move(messages[i]));
    }
  } else if (pike::HasNonWhitespace(first_prompt) ||
             !built.initial_attachments.empty()) {
    built.prompts.push_back(std::move(first_prompt));
  }
  return built;
}

}  // namespace pike::frontend
