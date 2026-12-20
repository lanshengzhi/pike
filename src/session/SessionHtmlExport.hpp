#pragma once

#include "SessionInternal.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/MediaBlobStore.hpp"

#include <span>
#include <string>
#include <string_view>

namespace pike::session::detail {

// Writes a self-contained HTML viewer of the active session branch
// (`template.html` + base64-encoded `SessionData` JSON). Resolves
// `output_path` relative to `default_cwd`; an empty `output_path` picks
// `pike-session-<source stem>.html` (or a timestamped name) in `default_cwd`.
[[nodiscard]] Result<std::string> ExportSnapshotToHtmlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view leaf_id, std::string_view default_cwd,
    std::string_view output_path, std::string_view source_session_path,
    const ExportSessionTheme& theme, const MediaBlobStore* media_blobs);

}  // namespace pike::session::detail
