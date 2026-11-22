#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {

struct HistoryEntry;

// First line of every pi JSONL v3 session file (`type: "session"`).
struct SessionHeader {
  int version{3};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::string parent_session{};
  bool operator==(const SessionHeader&) const = default;
};

// One durable Conversation Record as persisted in a JSONL v3 session file.
struct StoredRecord {
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::int64_t created_ms{0};
  std::string timestamp{};
  ConversationRecord record{};
};

struct SessionSnapshot {
  SessionHeader header{};
  SessionSummary summary{};
  std::vector<StoredRecord> records{};
};

// Stateless file load & export helpers (no JournalWriter instance needed).
[[nodiscard]] Result<SessionSnapshot> LoadSessionFile(
    std::string_view file_path, std::string_view cwd = {});

[[nodiscard]] Result<std::string> ExportBranchToJsonl(
    const SessionHeader& header,
    const std::vector<HistoryEntry>& branch_entries, std::string_view cwd = {},
    std::string_view output_path = {});

[[nodiscard]] Result<std::string> ExportSessionToHtml(
    const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
    std::string_view leaf_id, std::string_view system_prompt = {},
    std::string_view cwd = {}, std::string_view output_path = {});

// Single-ordered pi JSONL v3 persistence sink (GLOSSARY.md "Journal Writer",
// ADR-0009). Sessions persist to
// `<session-dir>/<timestamp>_<session-id>.jsonl` with lazy file creation (no
// empty file created before the first committed record) and strict in-memory
// operation when constructed via `InMemory()`.
class JournalWriter {
 public:
  // Opens a JSONL v3 session store rooted at `session_dir`. Never creates
  // `session_dir` or any `.jsonl` file eagerly. Empty `cwd` uses the process
  // working directory.
  static Result<JournalWriter> Open(std::string_view session_dir,
                                    std::string_view cwd = {});

  // Creates a strictly in-memory store (`--no-session`): never creates
  // directories or writes files on disk.
  static JournalWriter InMemory(std::string_view cwd = {});

  JournalWriter(JournalWriter&&) noexcept;
  JournalWriter& operator=(JournalWriter&&) noexcept;
  ~JournalWriter();
  JournalWriter(const JournalWriter&) = delete;
  JournalWriter& operator=(const JournalWriter&) = delete;

  // Registers a new session and immediately creates its `.jsonl` file with a
  // v3 header (plus optional `session_info` if `title` is non-empty). For lazy
  // creation, use ConversationHistory::Create or CreateSessionWithRecord.
  [[nodiscard]] Result<std::string> CreateSession(
      std::string_view title = {}, std::string_view session_id = {},
      std::string_view parent_session = {});

  // Atomically creates the `.jsonl` file (header + optional explicit
  // session_info + first record). Used by ConversationHistory so a run that
  // exits before its first commit leaves no empty `.jsonl` file behind.
  [[nodiscard]] Result<std::string> CreateSessionWithRecord(
      std::string_view session_id, std::string_view explicit_name,
      const ConversationRecord& record, std::string_view parent_session = {},
      std::string_view explicit_file_path = {});

  // Appends one tree-linked JSONL v3 entry to an existing session. Empty
  // `parent_record_id` encodes `"parentId": null` (root entry).
  [[nodiscard]] Result<std::string> Append(
      std::string_view session_id, std::string_view parent_record_id,
      const ConversationRecord& record, std::string_view explicit_id = {},
      std::string_view timestamp_override = {});

  [[nodiscard]] Result<std::vector<SessionSummary>> ListSessions() const;
  [[nodiscard]] Result<SessionSnapshot> LoadSession(
      std::string_view session_id_or_path) const;
  [[nodiscard]] Result<SessionSnapshot> LoadSessionFile(
      std::string_view file_path) const;

  // Forks `source_file` into a new `.jsonl` file in `session_dir()` with
  // updated `cwd` and `parentSession` pointing to `source_file`. Returns the
  // newly created session file path.
  [[nodiscard]] Result<std::string> ForkSessionFile(
      std::string_view source_file, std::string_view target_cwd = {},
      std::string_view new_session_id = {}) const;

  // Writes a new branched `.jsonl` session containing only `branch_entries`
  // (re-chained with inline labels stripped and resolved labels appended,
  // matching pi's `createBranchedSession`). Returns the new session file path
  // (or empty string when in-memory).
  [[nodiscard]] Result<std::string> CreateBranchedSessionFile(
      const SessionHeader& source_header, std::string_view source_file,
      const std::vector<HistoryEntry>& branch_entries,
      const std::unordered_map<
          std::string, std::pair<std::string, std::string>>& resolved_labels,
      std::string_view new_session_id = {}) const;

  // Clones all entries of the current session into a new `.jsonl` file with a
  // fresh session ID and `parentSession` pointing to `source_file`.
  [[nodiscard]] Result<std::string> CloneSessionFile(
      const SessionHeader& source_header, std::string_view source_file,
      const std::vector<HistoryEntry>& all_entries,
      std::string_view new_session_id = {}) const;

  // Validates and copies an external `.jsonl` file into `session_dir()`
  // (avoiding filename collisions), returning the stored file path.
  [[nodiscard]] Result<std::string> ImportSessionFile(
      std::string_view input_path) const;

  // Exports a branch as a self-contained JSONL v3 file (pi session-export.ts).
  [[nodiscard]] Result<std::string> ExportBranchToJsonl(
      const SessionHeader& header,
      const std::vector<HistoryEntry>& branch_entries,
      std::string_view output_path = {}) const;

  // Exports a session as a self-contained HTML file.
  [[nodiscard]] Result<std::string> ExportToHtml(
      const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
      std::string_view leaf_id, std::string_view system_prompt = {},
      std::string_view output_path = {}) const;

  // Registers an already-loaded or explicit session file path with the writer
  // so subsequent Append() calls write to that exact path.
  [[nodiscard]] Status RegisterLoadedSession(
      const SessionHeader& header, std::string_view file_path,
      const std::vector<StoredRecord>& records, bool flushed);

  [[nodiscard]] std::string_view session_dir() const noexcept;
  [[nodiscard]] std::string_view cwd() const noexcept;
  [[nodiscard]] bool is_persisted() const noexcept;
  [[nodiscard]] std::string SessionFileFor(std::string_view session_id) const;
  [[nodiscard]] std::string PlannedSessionFile(
      std::string_view session_id, std::string_view timestamp) const;

 private:
  struct Impl;
  explicit JournalWriter(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
