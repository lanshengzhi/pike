#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Result.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::frontend {

struct PromptInput {
  std::vector<std::string> prompts{};
  std::vector<AttachmentInput> initial_attachments{};
};

[[nodiscard]] bool HasFileArguments(std::span<const std::string> positionals);

// Filesystem work for a worker. Preserve @file order and attach media only
// to the first prompt, following any text from stdin.
[[nodiscard]] Result<PromptInput> BuildPromptInput(
    std::span<const std::string> positionals, std::string_view stdin_content,
    CancelToken token);

}  // namespace pike::frontend
