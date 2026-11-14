#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

// Listing projection for `pike sessions` and the TUI session selector. It
// lives in its own header so frontends can render session listings without
// including the session-internal JournalWriter.hpp (ADR-0004: frontends
// interact with pike_session only through SessionCommand + the Read Model;
// this read-only projection is part of that Read Model surface).
struct SessionSummary {
  std::string session_id{};
  std::int64_t created_ms{0};
  std::int64_t updated_ms{0};
  std::size_t record_count{0};
  std::string active_record_id{};
  std::string title{};
};

// Lists persisted sessions without ever creating the journal. An empty
// `journal_path` resolves DefaultSessionDatabasePath() (PIKE_SESSION_DB, then
// XDG, then HOME); a missing database file yields an empty list, not an
// error, so read-only listings stay side-effect free.
[[nodiscard]] Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view journal_path = {});

}  // namespace pike::session
