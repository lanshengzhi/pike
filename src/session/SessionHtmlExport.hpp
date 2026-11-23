#pragma once

#include "ConversationHistory.hpp"
#include "JournalWriter.hpp"
#include "pike/session/SessionCommand.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

[[nodiscard]] Result<std::string> ExportSessionToHtml(
    const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
    std::string_view leaf_id, std::string_view system_prompt,
    std::string_view cwd, std::string_view output_path,
    const std::optional<HtmlExportColors>& theme_colors);

namespace detail {

[[nodiscard]] std::string RenderHtmlDocument(
    const SessionHeader& header, const std::vector<HistoryEntry>& entries,
    std::string_view leaf_id, std::string_view system_prompt,
    const std::optional<HtmlExportColors>& theme_colors = std::nullopt);

}  // namespace detail
}  // namespace pike::session
