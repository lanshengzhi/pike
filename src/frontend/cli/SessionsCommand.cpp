#include "pike/cli/SessionsCommand.hpp"

#include "pike/session/JournalWriter.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <string_view>

namespace pike::cli {
namespace {

void WriteStderr(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

std::string FormatTimestamp(std::int64_t epoch_ms) {
  const std::time_t seconds =
      static_cast<std::time_t>(epoch_ms / 1000);
  std::tm utc{};
  if (::gmtime_r(&seconds, &utc) == nullptr) {
    return std::to_string(epoch_ms);
  }
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    return std::to_string(epoch_ms);
  }
  return buffer;
}

}  // namespace

int RunSessionsCommand() {
  auto db_path = pike::session::DefaultSessionDatabasePath();
  if (!db_path.has_value()) {
    WriteStderr(pike::FormatError(db_path.error()));
    return 2;
  }
  auto journal = pike::session::JournalReader::Open(*db_path);
  if (!journal.has_value()) {
    if (journal.error().code == pike::ErrorCode::kNotFound) {
      std::fputs("No sessions recorded.\n", stdout);
      return 0;
    }
    WriteStderr(pike::FormatError(journal.error()));
    return 2;
  }
  auto sessions = journal->ListSessions();
  if (!sessions.has_value()) {
    WriteStderr(pike::FormatError(sessions.error()));
    return 2;
  }

  if (sessions->empty()) {
    std::fputs("No sessions recorded.\n", stdout);
    return 0;
  }

  std::fputs("SESSION ID                       RECORDS  UPDATED               TITLE\n",
             stdout);
  for (const pike::session::SessionSummary& session : *sessions) {
    const std::string updated = FormatTimestamp(session.updated_ms);
    std::fprintf(stdout, "%-32s %7zu  %-20s %s\n",
                 session.session_id.c_str(), session.record_count,
                 updated.c_str(), session.title.c_str());
  }
  return 0;
}

}  // namespace pike::cli
