#include "pike/session/JournalWriter.hpp"

#include "GeneratedId.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::session {

namespace journal_wire {
struct RecordWire {
  std::string kind{};
  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string reasoning_signature{};
  std::vector<ToolCallRecord> tool_calls{};
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool success{true};
  std::string content{};
  std::string error_code{};
  std::string error_message{};
  std::string command{};
  std::string output{};
  std::int32_t exit_code{0};
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
  std::size_t compacted_record_count{0};
  std::string first_kept_record_id{};
  std::size_t kept_record_count{0};
  std::string outcome{};
  std::string finish_reason{};
};
}  // namespace journal_wire
using namespace journal_wire;
namespace {

constexpr std::int64_t kBusyTimeoutMs = 5000;

Error DbError(sqlite3* db, std::string_view context, int rc = SQLITE_ERROR) {
  return MakeError(ErrorCode::kDatabaseError,
                   std::string{context} + ": " + sqlite3_errmsg(db))
      .WithSysOrHttpCode(rc == SQLITE_ERROR ? sqlite3_extended_errcode(db)
                                            : rc);
}

Status ExecSql(sqlite3* db, const char* sql, std::string_view context) {
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
  if (rc != SQLITE_OK) {
    std::string message{context};
    message += ": ";
    message += errmsg != nullptr ? errmsg : sqlite3_errmsg(db);
    sqlite3_free(errmsg);
    return Fail(ErrorCode::kDatabaseError, std::move(message))
        .WithSysOrHttpCode(rc);
  }
  return Ok();
}

// Move-only sqlite3_stmt* RAII guard.
class Statement {
 public:
  Statement() = default;
  explicit Statement(sqlite3_stmt* stmt) : stmt_(stmt) {}
  ~Statement() {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
    }
  }
  Statement(Statement&& other) noexcept
      : stmt_(std::exchange(other.stmt_, nullptr)) {}
  Statement& operator=(Statement&& other) noexcept {
    if (this != &other) {
      if (stmt_ != nullptr) {
        sqlite3_finalize(stmt_);
      }
      stmt_ = std::exchange(other.stmt_, nullptr);
    }
    return *this;
  }
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

 private:
  sqlite3_stmt* stmt_{nullptr};
};

Result<Statement> Prepare(sqlite3* db, const char* sql,
                          std::string_view context) {
  sqlite3_stmt* stmt = nullptr;
  const int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    sqlite3_finalize(stmt);
    return std::unexpected(DbError(db, context, rc));
  }
  return Statement{stmt};
}

Result<void> BindText(sqlite3_stmt* stmt, int index, std::string_view value,
                      std::string_view context) {
  if (value.size() >
      static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return Fail(ErrorCode::kInvalidArgument,
                std::string{context} + ": value exceeds SQLite TEXT limit");
  }
  const int rc =
      sqlite3_bind_text(stmt, index, value.data(),
                        static_cast<int>(value.size()), SQLITE_TRANSIENT);
  if (rc != SQLITE_OK) {
    return Fail(ErrorCode::kDatabaseError,
                std::string{context} + ": failed to bind TEXT value")
        .WithSysOrHttpCode(rc);
  }
  return Ok();
}

std::string ColumnText(sqlite3_stmt* stmt, int column) {
  const unsigned char* raw = sqlite3_column_text(stmt, column);
  const int bytes = sqlite3_column_bytes(stmt, column);
  if (raw == nullptr || bytes <= 0) {
    return {};
  }
  return std::string{reinterpret_cast<const char*>(raw),
                     static_cast<std::size_t>(bytes)};
}

Result<std::vector<SessionSummary>> QuerySessionSummaries(sqlite3* db) {
  PIKE_ASSIGN_OR_RETURN(
      Statement stmt,
      Prepare(db,
              "SELECT s.id, s.created_ms, s.updated_ms, s.active_record_id,"
              " s.title, (SELECT COUNT(*) FROM records r"
              " WHERE r.session_id = s.id)"
              " FROM sessions s ORDER BY s.updated_ms DESC, s.id ASC;",
              "list sessions"));
  std::vector<SessionSummary> sessions;
  for (;;) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      return std::unexpected(DbError(db, "list sessions", rc));
    }
    SessionSummary summary;
    summary.session_id = ColumnText(stmt.get(), 0);
    summary.created_ms = sqlite3_column_int64(stmt.get(), 1);
    summary.updated_ms = sqlite3_column_int64(stmt.get(), 2);
    summary.active_record_id = ColumnText(stmt.get(), 3);
    summary.title = ColumnText(stmt.get(), 4);
    const std::int64_t count = sqlite3_column_int64(stmt.get(), 5);
    summary.record_count =
        count > 0 ? static_cast<std::size_t>(count) : std::size_t{0};
    sessions.push_back(std::move(summary));
  }
  return sessions;
}

std::int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string NormalizeTitle(std::string_view text, std::size_t max_bytes = 80) {
  std::string title;
  title.reserve(text.size() < max_bytes ? text.size() : max_bytes);
  bool previous_space = true;
  for (const char c : text) {
    if (title.size() >= max_bytes) {
      break;
    }
    const bool whitespace = c == '\n' || c == '\r' || c == '\t' || c == ' ';
    if (whitespace) {
      if (!previous_space) {
        title.push_back(' ');
        previous_space = true;
      }
      continue;
    }
    title.push_back(c);
    previous_space = false;
  }
  while (!title.empty() && title.back() == ' ') {
    title.pop_back();
  }
  // Do not leave a truncated UTF-8 sequence at the byte limit.
  while (!title.empty()) {
    const unsigned char last = static_cast<unsigned char>(title.back());
    if ((last & 0x80U) == 0) {
      break;
    }
    std::size_t start = title.size();
    while (start > 0 &&
           (static_cast<unsigned char>(title[start - 1]) & 0xC0U) == 0x80U) {
      --start;
    }
    if (start == 0) {
      title.clear();
      break;
    }
    const unsigned char lead = static_cast<unsigned char>(title[start - 1]);
    const std::size_t needed = lead >= 0xF0U   ? 4
                               : lead >= 0xE0U ? 3
                               : lead >= 0xC0U ? 2
                                               : 1;
    if (title.size() - (start - 1) == needed) {
      break;
    }
    title.resize(start - 1);
  }
  return title;
}

std::string TitleForRecord(const ConversationRecord& record) {
  if (const auto* prompt = std::get_if<UserPromptRecord>(&record)) {
    return NormalizeTitle(prompt->text);
  }
  return {};
}

class ImmediateTransaction {
 public:
  static Result<ImmediateTransaction> Begin(sqlite3* db) {
    char* errmsg = nullptr;
    const int rc =
        sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
      std::string message{"begin immediate transaction: "};
      message += errmsg != nullptr ? errmsg : sqlite3_errmsg(db);
      sqlite3_free(errmsg);
      return std::unexpected(
          MakeError(ErrorCode::kDatabaseError, std::move(message))
              .WithSysOrHttpCode(rc));
    }
    return ImmediateTransaction{db};
  }

  ~ImmediateTransaction() {
    if (active_) {
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  }
  ImmediateTransaction(ImmediateTransaction&& other) noexcept
      : db_(other.db_), active_(std::exchange(other.active_, false)) {}
  ImmediateTransaction& operator=(ImmediateTransaction&& other) noexcept {
    if (this != &other) {
      if (active_) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
      }
      db_ = other.db_;
      active_ = std::exchange(other.active_, false);
    }
    return *this;
  }
  ImmediateTransaction(const ImmediateTransaction&) = delete;
  ImmediateTransaction& operator=(const ImmediateTransaction&) = delete;

  Status Commit() {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
      std::string message{"commit transaction: "};
      message += errmsg != nullptr ? errmsg : sqlite3_errmsg(db_);
      sqlite3_free(errmsg);
      return Fail(ErrorCode::kDatabaseError, std::move(message))
          .WithSysOrHttpCode(rc);
    }
    active_ = false;
    return Ok();
  }

 private:
  explicit ImmediateTransaction(sqlite3* db) : db_(db) {}

  sqlite3* db_{nullptr};
  bool active_{true};
};

Result<void> EnsureParentDirectory(const std::string& path) {
  const std::filesystem::path db_path{path};
  const std::filesystem::path parent = db_path.parent_path();
  if (parent.empty()) {
    return Ok();
  }
  std::error_code ec;
  std::filesystem::create_directories(parent, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError,
                "cannot create session database directory '" + parent.string() +
                    "': " + ec.message());
  }
  return Ok();
}

// A non-empty WAL means committed rows may exist only in that file. Such a
// journal needs a normal read-only connection so SQLite can consult the WAL;
// an immutable snapshot would silently miss those commits.
bool HasPendingWal(const std::string& path) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path + "-wal", ec);
  return !ec && size > 0;
}

// Builds a file: URI that makes SQLite treat the database as immutable. This
// avoids creating -wal/-shm sidecars and works in read-only directories. Only
// safe when no pending WAL exists (see HasPendingWal).
std::string ImmutableReadOnlyUri(const std::string& path) {
  std::error_code ec;
  std::string absolute = std::filesystem::absolute(path, ec).string();
  if (ec) {
    absolute = path;
  }
  std::string uri{"file:"};
  constexpr char kHex[] = "0123456789ABCDEF";
  for (const char raw : absolute) {
    const auto c = static_cast<unsigned char>(raw);
    const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '/' || c == '-' ||
                            c == '.' || c == '_' || c == '~';
    if (unreserved) {
      uri.push_back(static_cast<char>(c));
    } else {
      uri.push_back('%');
      uri.push_back(kHex[c >> 4]);
      uri.push_back(kHex[c & 0x0F]);
    }
  }
  uri += "?mode=ro&immutable=1";
  return uri;
}

Result<sqlite3*> OpenReadOnlyDatabase(const std::string& path, bool immutable) {
  sqlite3* db = nullptr;
  const std::string target = immutable ? ImmutableReadOnlyUri(path) : path;
  int flags = SQLITE_OPEN_READONLY;
  if (immutable) {
    flags |= SQLITE_OPEN_URI;
  }
  const int rc = sqlite3_open_v2(target.c_str(), &db, flags, nullptr);
  if (rc != SQLITE_OK) {
    std::string message{"cannot open session database '"};
    message += path;
    message += "' read-only: ";
    message += db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    if (db != nullptr) {
      sqlite3_close_v2(db);
    }
    return Fail(ErrorCode::kDatabaseError, std::move(message))
        .WithSysOrHttpCode(rc);
  }
  sqlite3_busy_timeout(db, static_cast<int>(kBusyTimeoutMs));
  sqlite3_extended_result_codes(db, 1);
  return db;
}

Result<std::string> QueryJournalMode(sqlite3* db) {
  PIKE_ASSIGN_OR_RETURN(
      Statement stmt, Prepare(db, "PRAGMA journal_mode;", "read journal mode"));
  const int rc = sqlite3_step(stmt.get());
  if (rc != SQLITE_ROW) {
    return std::unexpected(DbError(db, "read journal mode", rc));
  }
  return ColumnText(stmt.get(), 0);
}

// Canonical JSON-in-column payload. Keeping one tolerant wire shape (all
// kind-specific fields present) makes schema evolution forward-compatible
// while preserving every field of every variant exactly.

RecordWire ToWire(const ConversationRecord& record) {
  RecordWire wire;
  wire.kind = std::string{ConversationRecordKind(record)};
  std::visit(
      [&wire](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          wire.text = value.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          wire.text = value.text;
          wire.text_signature = value.text_signature;
          wire.reasoning = value.reasoning;
          wire.reasoning_signature = value.reasoning_signature;
          wire.tool_calls = value.tool_calls;
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          wire.tool_call_id = value.tool_call_id;
          wire.tool_name = value.tool_name;
          wire.arguments_json = value.arguments_json;
          wire.success = value.success;
          wire.content = value.content;
          wire.error_code = value.error_code;
          wire.error_message = value.error_message;
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          wire.command = value.command;
          wire.output = value.output;
          wire.exit_code = value.exit_code;
          wire.success = value.success;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          wire.summary = value.summary;
          wire.source_branch_id = value.source_branch_id;
          wire.source_record_id = value.source_record_id;
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          wire.summary = value.summary;
          wire.compacted_record_count = value.compacted_record_count;
          wire.first_kept_record_id = value.first_kept_record_id;
          wire.kept_record_count = value.kept_record_count;
        } else if constexpr (std::is_same_v<T, RunOutcomeRecord>) {
          wire.outcome = value.outcome;
          wire.finish_reason = value.finish_reason;
          wire.error_code = value.error_code;
          wire.error_message = value.error_message;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return wire;
}

Result<std::string> SerializeRecord(const ConversationRecord& record) {
  const RecordWire wire = ToWire(record);
  std::string json;
  if (const auto ec = glz::write_json(wire, json); ec) {
    return Fail(ErrorCode::kInternal, "failed to encode conversation record: " +
                                          glz::format_error(ec, json));
  }
  return json;
}

Result<ConversationRecord> DeserializeRecord(std::string_view json) {
  constexpr auto kReadOpts = glz::opts{.error_on_unknown_keys = false};
  RecordWire wire;
  if (const auto ec = glz::read<kReadOpts>(wire, json); ec) {
    return Fail(ErrorCode::kParseError,
                "malformed conversation record payload: " +
                    glz::format_error(ec, json));
  }

  if (wire.kind == "user_prompt") {
    return ConversationRecord{UserPromptRecord{.text = std::move(wire.text)}};
  }
  if (wire.kind == "assistant_turn") {
    return ConversationRecord{AssistantTurnRecord{
        .text = std::move(wire.text),
        .text_signature = std::move(wire.text_signature),
        .reasoning = std::move(wire.reasoning),
        .reasoning_signature = std::move(wire.reasoning_signature),
        .tool_calls = std::move(wire.tool_calls),
    }};
  }
  if (wire.kind == "tool_execution") {
    return ConversationRecord{ToolExecutionRecord{
        .tool_call_id = std::move(wire.tool_call_id),
        .tool_name = std::move(wire.tool_name),
        .arguments_json = std::move(wire.arguments_json),
        .success = wire.success,
        .content = std::move(wire.content),
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
    }};
  }
  if (wire.kind == "user_bash") {
    return ConversationRecord{UserBashRecord{
        .command = std::move(wire.command),
        .output = std::move(wire.output),
        .exit_code = wire.exit_code,
        .success = wire.success,
    }};
  }
  if (wire.kind == "branch_summary") {
    return ConversationRecord{BranchSummaryRecord{
        .summary = std::move(wire.summary),
        .source_branch_id = std::move(wire.source_branch_id),
        .source_record_id = std::move(wire.source_record_id),
    }};
  }
  if (wire.kind == "compaction_boundary") {
    return ConversationRecord{CompactionBoundaryRecord{
        .summary = std::move(wire.summary),
        .compacted_record_count = wire.compacted_record_count,
        .first_kept_record_id = std::move(wire.first_kept_record_id),
        .kept_record_count = wire.kept_record_count,
    }};
  }
  if (wire.kind == "run_outcome") {
    return ConversationRecord{RunOutcomeRecord{
        .outcome = std::move(wire.outcome),
        .finish_reason = std::move(wire.finish_reason),
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
    }};
  }
  return Fail(ErrorCode::kParseError,
              "unknown conversation record kind '" + wire.kind + "'");
}

}  // namespace

struct JournalWriter::Impl {
  sqlite3* db{nullptr};
  std::string path{};
};

JournalWriter::JournalWriter(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

JournalWriter::JournalWriter(JournalWriter&&) noexcept = default;
JournalWriter& JournalWriter::operator=(JournalWriter&&) noexcept = default;

JournalWriter::~JournalWriter() {
  if (impl_ != nullptr && impl_->db != nullptr) {
    sqlite3_wal_checkpoint_v2(impl_->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                              nullptr, nullptr);
    sqlite3_close_v2(impl_->db);
    impl_->db = nullptr;
  }
}

Result<JournalWriter> JournalWriter::Open(std::string_view db_path) {
  if (db_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session database path must not be empty");
  }
  std::string path{db_path};
  if (path != ":memory:") {
    PIKE_TRY(EnsureParentDirectory(path));
  }

  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(
      path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (rc != SQLITE_OK) {
    std::string message{"cannot open session database '"};
    message += path;
    message += "': ";
    message += db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    if (db != nullptr) {
      sqlite3_close_v2(db);
    }
    return Fail(ErrorCode::kDatabaseError, std::move(message))
        .WithSysOrHttpCode(rc);
  }

  sqlite3_busy_timeout(db, static_cast<int>(kBusyTimeoutMs));
  sqlite3_extended_result_codes(db, 1);

  const char* kSetupSql = R"sql(
    PRAGMA journal_mode = WAL;
    PRAGMA synchronous = NORMAL;
    PRAGMA foreign_keys = ON;
    PRAGMA temp_store = MEMORY;
    PRAGMA wal_autocheckpoint = 1000;
    CREATE TABLE IF NOT EXISTS sessions (
      id               TEXT PRIMARY KEY,
      created_ms       INTEGER NOT NULL,
      updated_ms       INTEGER NOT NULL,
      active_record_id TEXT,
      title            TEXT NOT NULL DEFAULT ''
    );
    CREATE TABLE IF NOT EXISTS records (
      id           TEXT PRIMARY KEY,
      session_id   TEXT NOT NULL,
      parent_id    TEXT,
      seq          INTEGER NOT NULL,
      kind         TEXT NOT NULL,
      created_ms   INTEGER NOT NULL,
      payload_json TEXT NOT NULL,
      UNIQUE(session_id, seq),
      FOREIGN KEY(session_id) REFERENCES sessions(id) ON DELETE CASCADE
    );
    CREATE INDEX IF NOT EXISTS idx_records_session_seq
      ON records(session_id, seq);
  )sql";
  if (auto status = ExecSql(db, kSetupSql, "configure session database");
      !status.has_value()) {
    sqlite3_close_v2(db);
    return std::unexpected(std::move(status).error());
  }

  auto mode = QueryJournalMode(db);
  if (!mode.has_value()) {
    sqlite3_close_v2(db);
    return std::unexpected(std::move(mode).error());
  }
  if (*mode != "wal") {
    sqlite3_close_v2(db);
    return Fail(ErrorCode::kDatabaseError,
                "session journal did not enter WAL mode (got '" + *mode + "')");
  }

  auto impl = std::make_unique<Impl>();
  impl->db = db;
  impl->path = std::move(path);
  return JournalWriter{std::move(impl)};
}

Result<std::string> JournalWriter::CreateSession(std::string_view title) {
  const std::string id = detail::GenerateId("s-");
  const std::int64_t now = NowMs();
  const std::string normalized = NormalizeTitle(title);

  PIKE_ASSIGN_OR_RETURN(auto txn, ImmediateTransaction::Begin(impl_->db));
  PIKE_ASSIGN_OR_RETURN(Statement stmt,
                        Prepare(impl_->db,
                                "INSERT INTO sessions"
                                "(id, created_ms, updated_ms, active_record_id,"
                                " title) VALUES(?, ?, ?, NULL, ?);",
                                "insert session"));
  PIKE_TRY(BindText(stmt.get(), 1, id, "insert session"));
  sqlite3_bind_int64(stmt.get(), 2, now);
  sqlite3_bind_int64(stmt.get(), 3, now);
  PIKE_TRY(BindText(stmt.get(), 4, normalized, "insert session"));
  const int rc = sqlite3_step(stmt.get());
  if (rc != SQLITE_DONE) {
    return std::unexpected(DbError(impl_->db, "insert session", rc));
  }
  PIKE_TRY(txn.Commit());
  return id;
}

Result<std::string> JournalWriter::CreateSessionWithRecord(
    std::string_view session_id, std::string_view title,
    const ConversationRecord& record) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(std::string payload, SerializeRecord(record));
  const std::string record_id = detail::GenerateId("r-");
  const std::int64_t now = NowMs();
  std::string normalized = NormalizeTitle(title);
  if (normalized.empty()) {
    normalized = TitleForRecord(record);
  }
  sqlite3* db = impl_->db;

  PIKE_ASSIGN_OR_RETURN(auto txn, ImmediateTransaction::Begin(db));

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement insert,
        Prepare(db,
                "INSERT INTO sessions"
                "(id, created_ms, updated_ms, active_record_id, title)"
                " VALUES(?, ?, ?, NULL, ?);",
                "insert session"));
    PIKE_TRY(BindText(insert.get(), 1, session_id, "insert session"));
    sqlite3_bind_int64(insert.get(), 2, now);
    sqlite3_bind_int64(insert.get(), 3, now);
    PIKE_TRY(BindText(insert.get(), 4, normalized, "insert session"));
    const int rc = sqlite3_step(insert.get());
    if (rc != SQLITE_DONE) {
      if ((rc & 0xFF) == SQLITE_CONSTRAINT) {
        return Fail(ErrorCode::kAlreadyExists,
                    "session '" + std::string{session_id} + "' already exists");
      }
      return std::unexpected(DbError(db, "insert session", rc));
    }
  }

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement insert,
        Prepare(db,
                "INSERT INTO records"
                "(id, session_id, parent_id, seq, kind, created_ms,"
                " payload_json) VALUES(?, ?, NULL, 1, ?, ?, ?);",
                "insert first conversation record"));
    PIKE_TRY(BindText(insert.get(), 1, record_id,
                      "insert first conversation record"));
    PIKE_TRY(BindText(insert.get(), 2, session_id,
                      "insert first conversation record"));
    PIKE_TRY(BindText(insert.get(), 3, ConversationRecordKind(record),
                      "insert first conversation record"));
    sqlite3_bind_int64(insert.get(), 4, now);
    PIKE_TRY(
        BindText(insert.get(), 5, payload, "insert first conversation record"));
    const int rc = sqlite3_step(insert.get());
    if (rc != SQLITE_DONE) {
      return std::unexpected(
          DbError(db, "insert first conversation record", rc));
    }
  }

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement update,
        Prepare(db,
                "UPDATE sessions SET updated_ms = ?, active_record_id = ?"
                " WHERE id = ?;",
                "advance session cursor"));
    sqlite3_bind_int64(update.get(), 1, now);
    PIKE_TRY(BindText(update.get(), 2, record_id, "advance session cursor"));
    PIKE_TRY(BindText(update.get(), 3, session_id, "advance session cursor"));
    const int rc = sqlite3_step(update.get());
    if (rc != SQLITE_DONE) {
      return std::unexpected(DbError(db, "advance session cursor", rc));
    }
  }

  PIKE_TRY(txn.Commit());
  return record_id;
}

Result<std::string> JournalWriter::Append(std::string_view session_id,
                                          std::string_view parent_record_id,
                                          const ConversationRecord& record) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(std::string payload, SerializeRecord(record));
  const std::string id = detail::GenerateId("r-");
  const std::int64_t now = NowMs();
  const std::string title = TitleForRecord(record);
  sqlite3* db = impl_->db;

  PIKE_ASSIGN_OR_RETURN(auto txn, ImmediateTransaction::Begin(db));

  {
    PIKE_ASSIGN_OR_RETURN(Statement session_stmt,
                          Prepare(db, "SELECT 1 FROM sessions WHERE id = ?;",
                                  "find session for append"));
    PIKE_TRY(
        BindText(session_stmt.get(), 1, session_id, "find session for append"));
    if (sqlite3_step(session_stmt.get()) != SQLITE_ROW) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
  }

  if (!parent_record_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        Statement parent_stmt,
        Prepare(db, "SELECT 1 FROM records WHERE id = ? AND session_id = ?;",
                "find parent record"));
    PIKE_TRY(
        BindText(parent_stmt.get(), 1, parent_record_id, "find parent record"));
    PIKE_TRY(BindText(parent_stmt.get(), 2, session_id, "find parent record"));
    if (sqlite3_step(parent_stmt.get()) != SQLITE_ROW) {
      return Fail(ErrorCode::kNotFound, "parent record '" +
                                            std::string{parent_record_id} +
                                            "' is not part of session '" +
                                            std::string{session_id} + "'");
    }
  }

  std::int64_t next_seq = 1;
  {
    PIKE_ASSIGN_OR_RETURN(
        Statement seq_stmt,
        Prepare(db,
                "SELECT COALESCE(MAX(seq), 0) + 1 FROM records "
                "WHERE session_id = ?;",
                "allocate record sequence"));
    PIKE_TRY(
        BindText(seq_stmt.get(), 1, session_id, "allocate record sequence"));
    const int rc = sqlite3_step(seq_stmt.get());
    if (rc != SQLITE_ROW) {
      return std::unexpected(DbError(db, "allocate record sequence", rc));
    }
    next_seq = sqlite3_column_int64(seq_stmt.get(), 0);
  }

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement insert,
        Prepare(db,
                "INSERT INTO records"
                "(id, session_id, parent_id, seq, kind, created_ms,"
                " payload_json) VALUES(?, ?, ?, ?, ?, ?, ?);",
                "insert conversation record"));
    PIKE_TRY(BindText(insert.get(), 1, id, "insert conversation record"));
    PIKE_TRY(
        BindText(insert.get(), 2, session_id, "insert conversation record"));
    if (parent_record_id.empty()) {
      sqlite3_bind_null(insert.get(), 3);
    } else {
      PIKE_TRY(BindText(insert.get(), 3, parent_record_id,
                        "insert conversation record"));
    }
    sqlite3_bind_int64(insert.get(), 4, next_seq);
    PIKE_TRY(BindText(insert.get(), 5, ConversationRecordKind(record),
                      "insert conversation record"));
    sqlite3_bind_int64(insert.get(), 6, now);
    PIKE_TRY(BindText(insert.get(), 7, payload, "insert conversation record"));
    const int rc = sqlite3_step(insert.get());
    if (rc != SQLITE_DONE) {
      return std::unexpected(DbError(db, "insert conversation record", rc));
    }
  }

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement update,
        Prepare(db,
                "UPDATE sessions SET updated_ms = ?, active_record_id = ?,"
                " title = CASE WHEN title = '' THEN ? ELSE title END"
                " WHERE id = ?;",
                "advance session cursor"));
    sqlite3_bind_int64(update.get(), 1, now);
    PIKE_TRY(BindText(update.get(), 2, id, "advance session cursor"));
    PIKE_TRY(BindText(update.get(), 3, title, "advance session cursor"));
    PIKE_TRY(BindText(update.get(), 4, session_id, "advance session cursor"));
    const int rc = sqlite3_step(update.get());
    if (rc != SQLITE_DONE) {
      return std::unexpected(DbError(db, "advance session cursor", rc));
    }
    if (sqlite3_changes(db) == 0) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
  }

  PIKE_TRY(txn.Commit());
  return id;
}

Status JournalWriter::SetActiveCursor(std::string_view session_id,
                                      std::string_view record_id) {
  if (session_id.empty() || record_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id and record id must not be empty");
  }
  sqlite3* db = impl_->db;
  PIKE_ASSIGN_OR_RETURN(auto txn, ImmediateTransaction::Begin(db));

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement find,
        Prepare(db, "SELECT 1 FROM records WHERE id = ? AND session_id = ?;",
                "find active record"));
    PIKE_TRY(BindText(find.get(), 1, record_id, "find active record"));
    PIKE_TRY(BindText(find.get(), 2, session_id, "find active record"));
    if (sqlite3_step(find.get()) != SQLITE_ROW) {
      return Fail(ErrorCode::kNotFound, "record '" + std::string{record_id} +
                                            "' is not part of session '" +
                                            std::string{session_id} + "'");
    }
  }

  PIKE_ASSIGN_OR_RETURN(
      Statement update,
      Prepare(db,
              "UPDATE sessions SET active_record_id = ?, updated_ms = ?"
              " WHERE id = ?;",
              "move session cursor"));
  PIKE_TRY(BindText(update.get(), 1, record_id, "move session cursor"));
  sqlite3_bind_int64(update.get(), 2, NowMs());
  PIKE_TRY(BindText(update.get(), 3, session_id, "move session cursor"));
  const int rc = sqlite3_step(update.get());
  if (rc != SQLITE_DONE) {
    return std::unexpected(DbError(db, "move session cursor", rc));
  }
  if (sqlite3_changes(db) == 0) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  PIKE_TRY(txn.Commit());
  return Ok();
}

Result<std::vector<SessionSummary>> JournalWriter::ListSessions() const {
  return QuerySessionSummaries(impl_->db);
}

Result<SessionSnapshot> JournalWriter::LoadSession(
    std::string_view session_id) const {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  sqlite3* db = impl_->db;
  SessionSnapshot snapshot;

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement stmt,
        Prepare(db,
                "SELECT id, created_ms, updated_ms, active_record_id, title"
                " FROM sessions WHERE id = ?;",
                "load session"));
    PIKE_TRY(BindText(stmt.get(), 1, session_id, "load session"));
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
    if (rc != SQLITE_ROW) {
      return std::unexpected(DbError(db, "load session", rc));
    }
    snapshot.summary.session_id = ColumnText(stmt.get(), 0);
    snapshot.summary.created_ms = sqlite3_column_int64(stmt.get(), 1);
    snapshot.summary.updated_ms = sqlite3_column_int64(stmt.get(), 2);
    snapshot.summary.active_record_id = ColumnText(stmt.get(), 3);
    snapshot.summary.title = ColumnText(stmt.get(), 4);
  }

  {
    PIKE_ASSIGN_OR_RETURN(
        Statement stmt,
        Prepare(db,
                "SELECT id, parent_id, seq, created_ms, payload_json"
                " FROM records WHERE session_id = ? ORDER BY seq ASC;",
                "load session records"));
    PIKE_TRY(BindText(stmt.get(), 1, session_id, "load session records"));
    for (;;) {
      const int rc = sqlite3_step(stmt.get());
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        return std::unexpected(DbError(db, "load session records", rc));
      }
      StoredRecord stored;
      stored.id = ColumnText(stmt.get(), 0);
      stored.parent_id = ColumnText(stmt.get(), 1);
      stored.seq = sqlite3_column_int64(stmt.get(), 2);
      stored.created_ms = sqlite3_column_int64(stmt.get(), 3);
      const std::string payload = ColumnText(stmt.get(), 4);
      PIKE_ASSIGN_OR_RETURN(ConversationRecord record,
                            DeserializeRecord(payload));
      stored.record = std::move(record);
      snapshot.records.push_back(std::move(stored));
    }
  }

  snapshot.summary.record_count = snapshot.records.size();

  // Validate the persisted tree shape: every parent must exist in this
  // session, the active cursor must reference a stored record, and the parent
  // links must form a forest (no cycles).
  std::unordered_map<std::string, const StoredRecord*> by_id;
  by_id.reserve(snapshot.records.size());
  for (const StoredRecord& stored : snapshot.records) {
    by_id.emplace(stored.id, &stored);
  }
  for (const StoredRecord& stored : snapshot.records) {
    if (!stored.parent_id.empty() && !by_id.contains(stored.parent_id)) {
      return Fail(ErrorCode::kDatabaseError,
                  "record '" + stored.id + "' references missing parent '" +
                      stored.parent_id + "'");
    }
  }
  std::unordered_set<std::string> validated;
  validated.reserve(snapshot.records.size());
  for (const StoredRecord& stored : snapshot.records) {
    if (validated.contains(stored.id)) {
      continue;
    }
    std::unordered_set<std::string> path;
    std::vector<std::string> path_ids;
    const StoredRecord* node = &stored;
    while (node != nullptr && !validated.contains(node->id)) {
      if (!path.insert(node->id).second) {
        return Fail(ErrorCode::kDatabaseError,
                    "session '" + snapshot.summary.session_id +
                        "' contains a parent cycle involving record '" +
                        node->id + "'");
      }
      path_ids.push_back(node->id);
      if (node->parent_id.empty()) {
        break;
      }
      const auto parent = by_id.find(node->parent_id);
      if (parent == by_id.end()) {
        break;  // Already reported as a missing parent above.
      }
      node = parent->second;
    }
    validated.insert(path_ids.begin(), path_ids.end());
  }
  if (!snapshot.summary.active_record_id.empty() &&
      !by_id.contains(snapshot.summary.active_record_id)) {
    return Fail(ErrorCode::kDatabaseError,
                "session '" + snapshot.summary.session_id +
                    "' active cursor references a missing record");
  }
  return snapshot;
}

Result<std::string> JournalWriter::JournalMode() const {
  return QueryJournalMode(impl_->db);
}

std::string_view JournalWriter::path() const noexcept { return impl_->path; }

struct JournalReader::Impl {
  sqlite3* db{nullptr};
  std::string path{};

  ~Impl() {
    if (db != nullptr) {
      sqlite3_close_v2(db);
      db = nullptr;
    }
  }
};

JournalReader::JournalReader(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

JournalReader::JournalReader(JournalReader&&) noexcept = default;
JournalReader& JournalReader::operator=(JournalReader&&) noexcept = default;
JournalReader::~JournalReader() = default;

Result<JournalReader> JournalReader::Open(std::string_view db_path) {
  if (db_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session database path must not be empty");
  }
  std::string path{db_path};
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (ec) {
      return Fail(ErrorCode::kIoError, "cannot inspect session database '" +
                                           path + "': " + ec.message());
    }
    return Fail(ErrorCode::kNotFound,
                "session database '" + path + "' does not exist");
  }

  // No pending WAL: an immutable snapshot is both non-creating and safe. A
  // pending WAL needs a normal read-only connection so SQLite can read it.
  PIKE_ASSIGN_OR_RETURN(sqlite3 * db,
                        OpenReadOnlyDatabase(path, !HasPendingWal(path)));
  auto impl = std::make_unique<Impl>();
  impl->db = db;
  impl->path = std::move(path);
  return JournalReader{std::move(impl)};
}

Result<std::vector<SessionSummary>> JournalReader::ListSessions() const {
  sqlite3* db = impl_->db;
  {
    // A never-used or zero-byte database has no pike schema yet; listing it is
    // an empty journal rather than a storage failure.
    PIKE_ASSIGN_OR_RETURN(
        Statement stmt,
        Prepare(db,
                "SELECT 1 FROM sqlite_master WHERE type = 'table'"
                " AND name = 'sessions';",
                "inspect session journal schema"));
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      return std::vector<SessionSummary>{};
    }
    if (rc != SQLITE_ROW) {
      return std::unexpected(DbError(db, "inspect session journal schema", rc));
    }
  }
  return QuerySessionSummaries(db);
}

std::string_view JournalReader::path() const noexcept { return impl_->path; }

Result<std::string> DefaultSessionDatabasePath() {
  if (const char* env = std::getenv("PIKE_SESSION_DB");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  if (const char* xdg = std::getenv("XDG_DATA_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return std::string{xdg} + "/pike/sessions.db";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::string{home} + "/.local/share/pike/sessions.db";
  }
  return Fail(ErrorCode::kInvalidArgument,
              "cannot resolve the session database path: set PIKE_SESSION_DB, "
              "XDG_DATA_HOME, or HOME");
}

Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view journal_path) {
  std::string path;
  if (journal_path.empty()) {
    PIKE_ASSIGN_OR_RETURN(path, DefaultSessionDatabasePath());
  } else {
    path = std::string{journal_path};
  }
  auto journal = JournalReader::Open(path);
  if (!journal.has_value()) {
    // A missing journal means "no sessions yet", never an error, and the
    // read-only open already guarantees no database file is created.
    if (journal.error().code == ErrorCode::kNotFound) {
      return std::vector<SessionSummary>{};
    }
    return std::unexpected(journal.error());
  }
  return journal->ListSessions();
}

}  // namespace pike::session
