#include "SqliteSessionStore.hpp"

#include "GeneratedId.hpp"
#include "SqliteRecordCodec.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

namespace fs = std::filesystem;

constexpr const char* kSchemaSql = R"SQL(
PRAGMA journal_mode = WAL;
PRAGMA synchronous = NORMAL;
PRAGMA busy_timeout = 1000;
PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS sessions (
    session_id        TEXT PRIMARY KEY,
    parent_session_id TEXT NOT NULL DEFAULT '',
    agent_role        TEXT NOT NULL DEFAULT 'root',
    workspace_root    TEXT NOT NULL DEFAULT '',
    worktree_path     TEXT NOT NULL DEFAULT '',
    title             TEXT NOT NULL DEFAULT '',
    name              TEXT NOT NULL DEFAULT '',
    active_cursor_id  TEXT NOT NULL DEFAULT '',
    created_at_ms     INTEGER NOT NULL,
    updated_at_ms     INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_sessions_workspace_updated
    ON sessions(workspace_root, updated_at_ms DESC);

CREATE TABLE IF NOT EXISTS records (
    session_id        TEXT NOT NULL REFERENCES sessions(session_id) ON DELETE CASCADE,
    record_id         TEXT NOT NULL,
    parent_id         TEXT NOT NULL DEFAULT '',
    seq               INTEGER NOT NULL,
    kind              TEXT NOT NULL,
    payload_json      TEXT NOT NULL,
    input_tokens      INTEGER NOT NULL DEFAULT 0,
    output_tokens     INTEGER NOT NULL DEFAULT 0,
    cache_read_tokens INTEGER NOT NULL DEFAULT 0,
    cost_usd          REAL NOT NULL DEFAULT 0.0,
    created_at_ms     INTEGER NOT NULL,
    PRIMARY KEY (session_id, record_id)
);

CREATE INDEX IF NOT EXISTS idx_records_session_seq ON records(session_id, seq);

CREATE VIRTUAL TABLE IF NOT EXISTS records_fts USING fts5(
    session_id UNINDEXED,
    record_id UNINDEXED,
    kind UNINDEXED,
    searchable_text
);
)SQL";

// Sanitizes arbitrary user search input into safe quoted FTS5 phrase/token
// expressions so punctuation (`::`, `--flag`, `-`, `"`) never triggers FTS5
// syntax errors.
std::string BuildSafeFtsQuery(std::string_view raw_query, bool join_or) {
  std::vector<std::string> tokens;
  std::string current;
  for (const char c : raw_query) {
    const auto uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) != 0 || c == '_') {
      current.push_back(c);
    } else if (!current.empty()) {
      tokens.push_back(std::move(current));
      current.clear();
    }
  }
  if (!current.empty()) {
    tokens.push_back(std::move(current));
  }
  if (tokens.empty()) {
    return {};
  }
  std::string expr;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (i > 0) {
      expr += join_or ? " OR " : " ";
    }
    expr += '"';
    expr += tokens[i];
    expr += '"';
  }
  return expr;
}

std::string MakeFileUriImmutable(std::string_view db_path) {
  std::string uri = "file:";
  for (const char c : db_path) {
    if (c == '?') {
      uri += "%3f";
    } else if (c == '#') {
      uri += "%23";
    } else if (c == '%') {
      uri += "%25";
    } else {
      uri.push_back(c);
    }
  }
  uri += "?immutable=1";
  return uri;
}

struct StmtGuard {
  sqlite3_stmt* stmt{nullptr};
  StmtGuard() noexcept = default;
  ~StmtGuard() {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
  }
  StmtGuard(const StmtGuard&) = delete;
  StmtGuard& operator=(const StmtGuard&) = delete;
  StmtGuard(StmtGuard&&) = delete;
  StmtGuard& operator=(StmtGuard&&) = delete;
};

struct TempDbGuard {
  sqlite3* handle{nullptr};
  bool owns{false};
  TempDbGuard(sqlite3* db_handle, bool owns_handle) noexcept
      : handle(db_handle), owns(owns_handle) {}
  ~TempDbGuard() {
    if (owns && handle != nullptr) {
      sqlite3_close(handle);
    }
  }
  TempDbGuard(const TempDbGuard&) = delete;
  TempDbGuard& operator=(const TempDbGuard&) = delete;
  TempDbGuard(TempDbGuard&&) = delete;
  TempDbGuard& operator=(TempDbGuard&&) = delete;
};

std::string ColumnText(sqlite3_stmt* stmt, int col) {
  const unsigned char* raw = sqlite3_column_text(stmt, col);
  const int len = sqlite3_column_bytes(stmt, col);
  if (raw == nullptr || len <= 0) {
    return {};
  }
  return std::string{reinterpret_cast<const char*>(raw),
                     static_cast<std::size_t>(len)};
}

std::string ExtractSessionIdPart(std::string_view id_or_locator) {
  if (const auto split = SplitSessionLocator(id_or_locator);
      split.has_value()) {
    return split->second;
  }
  return std::string{id_or_locator};
}

Status ExecSql(sqlite3* db, const char* sql) {
  char* err_msg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string msg = err_msg != nullptr ? err_msg : sqlite3_errmsg(db);
    if (err_msg != nullptr) {
      sqlite3_free(err_msg);
    }
    return Fail(ErrorCode::kIoError, "SQLite error: " + msg);
  }
  return Ok();
}

bool HasTableColumn(sqlite3* db, const char* col_name) {
  StmtGuard g;
  if (sqlite3_prepare_v2(db, "PRAGMA table_info(sessions);", -1, &g.stmt,
                         nullptr) != SQLITE_OK) {
    return false;
  }
  while (sqlite3_step(g.stmt) == SQLITE_ROW) {
    if (ColumnText(g.stmt, 1) == col_name) {
      return true;
    }
  }
  return false;
}

Status EnsureSessionRoleAndWorktreeColumns(sqlite3* db) {
  if (!HasTableColumn(db, "agent_role")) {
    PIKE_TRY(ExecSql(
        db,
        "ALTER TABLE sessions ADD COLUMN agent_role TEXT NOT NULL DEFAULT "
        "'root';"));
  }
  if (!HasTableColumn(db, "worktree_path")) {
    PIKE_TRY(ExecSql(
        db,
        "ALTER TABLE sessions ADD COLUMN worktree_path TEXT NOT NULL DEFAULT "
        "'';"));
  }
  return Ok();
}

}  // namespace

struct SqliteSessionStore::Impl {
  bool persisted{false};
  std::string db_path{};
  std::string session_dir{};
  std::string cwd{};
  mutable sqlite3* db{nullptr};
  mutable bool schema_initialized{false};

  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() { Close(); }

  void Close() noexcept {
    if (db != nullptr) {
      sqlite3_close(db);
      db = nullptr;
      schema_initialized = false;
    }
  }

  Status EnsureWritableDb() {
    if (db != nullptr && schema_initialized) {
      return Ok();
    }
    if (!persisted) {
      if (db == nullptr) {
        if (sqlite3_open_v2(":memory:", &db,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                            nullptr) != SQLITE_OK) {
          const std::string err =
              db != nullptr ? sqlite3_errmsg(db) : "out of memory";
          Close();
          return Fail(ErrorCode::kIoError,
                      "Failed to open in-memory SQLite store: " + err);
        }
      }
      PIKE_TRY(ExecSql(db, kSchemaSql));
      PIKE_TRY(EnsureSessionRoleAndWorktreeColumns(db));
      schema_initialized = true;
      return Ok();
    }

    if (db != nullptr && sqlite3_db_readonly(db, "main") == 1) {
      Close();
    }
    if (db == nullptr) {
      std::error_code ec;
      const fs::path parent = fs::path{db_path}.parent_path();
      if (!parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
          return Fail(ErrorCode::kIoError,
                      "Failed to create session database directory '" +
                          parent.string() + "': " + ec.message());
        }
      }
      if (sqlite3_open_v2(db_path.c_str(), &db,
                          SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                          nullptr) != SQLITE_OK) {
        const std::string err =
            db != nullptr ? sqlite3_errmsg(db) : "open failed";
        Close();
        return Fail(ErrorCode::kIoError,
                    "Failed to open SQLite store '" + db_path + "': " + err);
      }
    }
    PIKE_TRY(ExecSql(db, kSchemaSql));
    PIKE_TRY(EnsureSessionRoleAndWorktreeColumns(db));
    schema_initialized = true;
    return Ok();
  }

  Result<sqlite3*> BorrowReadableDb(bool& owns_temp_handle) const {
    owns_temp_handle = false;
    if (db != nullptr) {
      return db;
    }
    if (!persisted) {
      return static_cast<sqlite3*>(nullptr);
    }
    std::error_code ec;
    if (!fs::is_regular_file(fs::path{db_path}, ec) || ec ||
        fs::file_size(fs::path{db_path}, ec) == 0 || ec) {
      return static_cast<sqlite3*>(nullptr);
    }

    {
      sqlite3* temp = nullptr;
      const int open_rc = sqlite3_open_v2(db_path.c_str(), &temp,
                                          SQLITE_OPEN_READONLY, nullptr);
      TempDbGuard guard{temp, temp != nullptr};
      if (open_rc == SQLITE_OK) {
        sqlite3_busy_timeout(guard.handle, 1000);
        StmtGuard probe;
        if (sqlite3_prepare_v2(guard.handle,
                               "SELECT 1 FROM sqlite_master LIMIT 1;", -1,
                               &probe.stmt, nullptr) == SQLITE_OK) {
          guard.owns = false;
          owns_temp_handle = true;
          return guard.handle;
        }
      }
    }

    const std::string uri = MakeFileUriImmutable(db_path);
    sqlite3* temp = nullptr;
    const int uri_rc = sqlite3_open_v2(
        uri.c_str(), &temp, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    TempDbGuard guard{temp, temp != nullptr};
    if (uri_rc != SQLITE_OK) {
      const std::string err = guard.handle != nullptr
                                  ? sqlite3_errmsg(guard.handle)
                                  : "readonly open failed";
      return Fail(
          ErrorCode::kIoError,
          "Failed to open SQLite store read-only '" + db_path + "': " + err);
    }
    guard.owns = false;
    owns_temp_handle = true;
    return guard.handle;
  }

  Result<std::int64_t> NextSeqForSession(std::string_view session_id) {
    StmtGuard g;
    if (sqlite3_prepare_v2(db,
                           "SELECT COALESCE(MAX(seq), 0) + 1 FROM records "
                           "WHERE session_id = ?1;",
                           -1, &g.stmt, nullptr) != SQLITE_OK) {
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_STATIC);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) {
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
    }
    return sqlite3_column_int64(g.stmt, 0);
  }

  Result<std::string> AllocateRecordId(std::string_view session_id,
                                       std::string_view override_id) {
    if (!override_id.empty()) {
      return std::string{override_id};
    }
    StmtGuard g;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM records WHERE session_id = ?1 AND record_id = ?2;",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
    }
    for (int i = 0; i < 64; ++i) {
      std::string cand = detail::GenerateShortHexId();
      sqlite3_reset(g.stmt);
      sqlite3_bind_text(g.stmt, 1, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      sqlite3_bind_text(g.stmt, 2, cand.data(), static_cast<int>(cand.size()),
                        SQLITE_STATIC);
      if (sqlite3_step(g.stmt) != SQLITE_ROW) {
        return cand;
      }
    }
    return detail::GenerateSessionId();
  }

  Status InsertRecordInternal(std::string_view session_id,
                              std::string_view record_id,
                              std::string_view parent_id, std::int64_t seq,
                              std::int64_t created_ms,
                              const ConversationRecord& record) {
    const std::string_view kind = ConversationRecordKind(record);
    const std::string payload = detail::EncodeRecordPayloadJson(record);
    const detail::RecordMetrics metrics = detail::ExtractRecordMetrics(record);

    {
      StmtGuard g;
      if (sqlite3_prepare_v2(
              db,
              "INSERT INTO records(session_id, record_id, parent_id, seq, "
              "kind, payload_json, input_tokens, output_tokens, "
              "cache_read_tokens, cost_usd, created_at_ms) "
              "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);",
              -1, &g.stmt, nullptr) != SQLITE_OK) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
      sqlite3_bind_text(g.stmt, 1, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      sqlite3_bind_text(g.stmt, 2, record_id.data(),
                        static_cast<int>(record_id.size()), SQLITE_STATIC);
      sqlite3_bind_text(g.stmt, 3, parent_id.data(),
                        static_cast<int>(parent_id.size()), SQLITE_STATIC);
      sqlite3_bind_int64(g.stmt, 4, seq);
      sqlite3_bind_text(g.stmt, 5, kind.data(), static_cast<int>(kind.size()),
                        SQLITE_STATIC);
      sqlite3_bind_text(g.stmt, 6, payload.data(),
                        static_cast<int>(payload.size()), SQLITE_STATIC);
      sqlite3_bind_int64(g.stmt, 7, metrics.input_tokens);
      sqlite3_bind_int64(g.stmt, 8, metrics.output_tokens);
      sqlite3_bind_int64(g.stmt, 9, metrics.cache_read_tokens);
      sqlite3_bind_double(g.stmt, 10, metrics.cost_usd);
      sqlite3_bind_int64(g.stmt, 11, created_ms);
      if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
    }

    if (!metrics.searchable_text.empty()) {
      StmtGuard fts;
      if (sqlite3_prepare_v2(
              db,
              "INSERT INTO records_fts(session_id, record_id, kind, "
              "searchable_text) VALUES(?1, ?2, ?3, ?4);",
              -1, &fts.stmt, nullptr) != SQLITE_OK) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
      sqlite3_bind_text(fts.stmt, 1, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      sqlite3_bind_text(fts.stmt, 2, record_id.data(),
                        static_cast<int>(record_id.size()), SQLITE_STATIC);
      sqlite3_bind_text(fts.stmt, 3, kind.data(), static_cast<int>(kind.size()),
                        SQLITE_STATIC);
      sqlite3_bind_text(fts.stmt, 4, metrics.searchable_text.data(),
                        static_cast<int>(metrics.searchable_text.size()),
                        SQLITE_STATIC);
      if (sqlite3_step(fts.stmt) != SQLITE_DONE) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
    }

    if (const auto* info = std::get_if<SessionInfoRecord>(&record)) {
      const std::string sanitized =
          detail::SanitizeSessionName(info->name.value_or(""));
      StmtGuard up;
      if (sqlite3_prepare_v2(
              db,
              "UPDATE sessions SET name = ?1, "
              "title = CASE WHEN ?1 != '' THEN ?1 ELSE title END, "
              "active_cursor_id = ?2, updated_at_ms = MAX(updated_at_ms, ?3) "
              "WHERE session_id = ?4;",
              -1, &up.stmt, nullptr) != SQLITE_OK) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
      sqlite3_bind_text(up.stmt, 1, sanitized.data(),
                        static_cast<int>(sanitized.size()), SQLITE_STATIC);
      sqlite3_bind_text(up.stmt, 2, record_id.data(),
                        static_cast<int>(record_id.size()), SQLITE_STATIC);
      sqlite3_bind_int64(up.stmt, 3, created_ms);
      sqlite3_bind_text(up.stmt, 4, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      if (sqlite3_step(up.stmt) != SQLITE_DONE) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
    } else if (const auto* user = std::get_if<UserPromptRecord>(&record)) {
      const std::string sanitized_prompt =
          detail::SanitizeSessionName(user->text);
      StmtGuard up;
      if (sqlite3_prepare_v2(
              db,
              "UPDATE sessions SET "
              "title = CASE WHEN name != '' THEN name "
              "             WHEN title = '' THEN ?1 ELSE title END, "
              "active_cursor_id = ?2, updated_at_ms = MAX(updated_at_ms, ?3) "
              "WHERE session_id = ?4;",
              -1, &up.stmt, nullptr) != SQLITE_OK) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
      sqlite3_bind_text(up.stmt, 1, sanitized_prompt.data(),
                        static_cast<int>(sanitized_prompt.size()),
                        SQLITE_STATIC);
      sqlite3_bind_text(up.stmt, 2, record_id.data(),
                        static_cast<int>(record_id.size()), SQLITE_STATIC);
      sqlite3_bind_int64(up.stmt, 3, created_ms);
      sqlite3_bind_text(up.stmt, 4, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      if (sqlite3_step(up.stmt) != SQLITE_DONE) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
    } else {
      StmtGuard up;
      if (sqlite3_prepare_v2(
              db,
              "UPDATE sessions SET active_cursor_id = ?1, "
              "updated_at_ms = MAX(updated_at_ms, ?2) WHERE session_id = ?3;",
              -1, &up.stmt, nullptr) != SQLITE_OK) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
      sqlite3_bind_text(up.stmt, 1, record_id.data(),
                        static_cast<int>(record_id.size()), SQLITE_STATIC);
      sqlite3_bind_int64(up.stmt, 2, created_ms);
      sqlite3_bind_text(up.stmt, 3, session_id.data(),
                        static_cast<int>(session_id.size()), SQLITE_STATIC);
      if (sqlite3_step(up.stmt) != SQLITE_DONE) {
        return Fail(ErrorCode::kIoError, sqlite3_errmsg(db));
      }
    }
    return Ok();
  }

  std::string MakeLocator(std::string_view session_id) const {
    if (!persisted || db_path.empty() || session_id.empty()) {
      return std::string{session_id};
    }
    return db_path + "#" + std::string{session_id};
  }

  std::string NormalizeParentId(std::string_view parent_locator_or_id) const {
    if (parent_locator_or_id.empty()) {
      return {};
    }
    return ExtractSessionIdPart(parent_locator_or_id);
  }

  std::string FormatParentLocator(std::string_view parent_session_id) const {
    if (parent_session_id.empty()) {
      return {};
    }
    if (SplitSessionLocator(parent_session_id).has_value()) {
      return std::string{parent_session_id};
    }
    return MakeLocator(parent_session_id);
  }
};

SqliteSessionStore::SqliteSessionStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

SqliteSessionStore::~SqliteSessionStore() = default;
SqliteSessionStore::SqliteSessionStore(SqliteSessionStore&&) noexcept = default;
SqliteSessionStore& SqliteSessionStore::operator=(
    SqliteSessionStore&&) noexcept = default;

SqliteSessionStore SqliteSessionStore::InMemory(std::string_view cwd) {
  auto impl = std::make_unique<Impl>();
  impl->persisted = false;
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);
  return SqliteSessionStore{std::move(impl)};
}

Result<SqliteSessionStore> SqliteSessionStore::Open(
    std::string_view db_path_or_dir, std::string_view cwd) {
  if (db_path_or_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "SqliteSessionStore::Open requires a non-empty path");
  }
  auto impl = std::make_unique<Impl>();
  impl->persisted = true;
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);

  const std::string norm = detail::NormalizePath(db_path_or_dir);
  if (norm.ends_with(".db") || norm.ends_with(".sqlite") ||
      norm.ends_with(".sqlite3")) {
    impl->db_path = norm;
    impl->session_dir = fs::path{norm}.parent_path().string();
  } else {
    impl->session_dir = norm;
    impl->db_path = (fs::path{norm} / "pike.db").string();
  }
  return SqliteSessionStore{std::move(impl)};
}

bool SqliteSessionStore::is_persisted() const noexcept {
  return impl_->persisted;
}

std::string_view SqliteSessionStore::db_path() const noexcept {
  return impl_->db_path;
}

std::string_view SqliteSessionStore::session_dir() const noexcept {
  return impl_->session_dir;
}

std::string_view SqliteSessionStore::cwd() const noexcept { return impl_->cwd; }

std::string SqliteSessionStore::LocatorFor(std::string_view session_id) const {
  return impl_->MakeLocator(session_id);
}

Status SqliteSessionStore::EnsureSessionRow(std::string_view session_id,
                                            std::string_view explicit_name,
                                            std::string_view parent_session,
                                            std::string_view workspace_override,
                                            std::string_view agent_role,
                                            std::string_view worktree_path) {
  PIKE_TRY(impl_->EnsureWritableDb());
  const std::int64_t now_ms = detail::NowMs();
  const std::string sanitized_name = detail::SanitizeSessionName(explicit_name);
  const std::string parent_id = impl_->NormalizeParentId(parent_session);
  const std::string ws = workspace_override.empty()
                             ? impl_->cwd
                             : detail::NormalizePath(workspace_override);
  const std::string_view role = agent_role.empty() ? "root" : agent_role;

  StmtGuard g;
  if (sqlite3_prepare_v2(
          impl_->db,
          "INSERT OR IGNORE INTO sessions(session_id, parent_session_id, "
          "agent_role, workspace_root, worktree_path, title, name, "
          "active_cursor_id, created_at_ms, updated_at_ms) "
          "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, '', ?8, ?8);",
          -1, &g.stmt, nullptr) != SQLITE_OK) {
    return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
  }
  sqlite3_bind_text(g.stmt, 1, session_id.data(),
                    static_cast<int>(session_id.size()), SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 2, parent_id.data(),
                    static_cast<int>(parent_id.size()), SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 3, role.data(), static_cast<int>(role.size()),
                    SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 4, ws.data(), static_cast<int>(ws.size()),
                    SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 5, worktree_path.data(),
                    static_cast<int>(worktree_path.size()), SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 6, sanitized_name.data(),
                    static_cast<int>(sanitized_name.size()), SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 7, sanitized_name.data(),
                    static_cast<int>(sanitized_name.size()), SQLITE_STATIC);
  sqlite3_bind_int64(g.stmt, 8, now_ms);
  if (sqlite3_step(g.stmt) != SQLITE_DONE) {
    return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
  }
  return Ok();
}

Result<std::string> SqliteSessionStore::CreateSessionWithRecord(
    std::string_view session_id, std::string_view explicit_name,
    const ConversationRecord& record, std::string_view parent_session,
    std::string_view record_id_override, std::string_view timestamp_iso,
    std::string_view workspace_override, std::string_view agent_role,
    std::string_view worktree_path) {
  PIKE_TRY(impl_->EnsureWritableDb());

  const std::int64_t now_ms = timestamp_iso.empty()
                                  ? detail::NowMs()
                                  : detail::ParseIsoTimestampMs(timestamp_iso)
                                        .value_or(detail::NowMs());
  const std::string sanitized_name = detail::SanitizeSessionName(explicit_name);
  const std::string parent_id = impl_->NormalizeParentId(parent_session);
  const std::string ws = workspace_override.empty()
                             ? impl_->cwd
                             : detail::NormalizePath(workspace_override);
  const std::string_view role = agent_role.empty() ? "root" : agent_role;

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::string> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  {
    StmtGuard g;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT OR REPLACE INTO sessions(session_id, parent_session_id, "
            "agent_role, workspace_root, worktree_path, title, name, "
            "active_cursor_id, created_at_ms, updated_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, '', ?8, ?8);",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
    sqlite3_bind_text(g.stmt, 1, session_id.data(),
                      static_cast<int>(session_id.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 2, parent_id.data(),
                      static_cast<int>(parent_id.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 3, role.data(), static_cast<int>(role.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 4, ws.data(), static_cast<int>(ws.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 5, worktree_path.data(),
                      static_cast<int>(worktree_path.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 6, sanitized_name.data(),
                      static_cast<int>(sanitized_name.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 7, sanitized_name.data(),
                      static_cast<int>(sanitized_name.size()), SQLITE_STATIC);
    sqlite3_bind_int64(g.stmt, 8, now_ms);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
  }

  auto rec_id = impl_->AllocateRecordId(session_id, record_id_override);
  if (!rec_id.has_value()) {
    return rollback_on_fail(std::unexpected(std::move(rec_id.error())));
  }
  if (const Status st = impl_->InsertRecordInternal(session_id, *rec_id, "", 1,
                                                    now_ms, record);
      !st.has_value()) {
    return rollback_on_fail(std::move(st));
  }

  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  return *rec_id;
}

Result<std::string> SqliteSessionStore::Append(
    std::string_view session_id, std::string_view parent_id,
    const ConversationRecord& record, std::string_view record_id_override,
    std::string_view timestamp_iso) {
  PIKE_TRY(impl_->EnsureWritableDb());
  const std::int64_t created_ms =
      timestamp_iso.empty() ? detail::NowMs()
                            : detail::ParseIsoTimestampMs(timestamp_iso)
                                  .value_or(detail::NowMs());

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::string> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  auto seq = impl_->NextSeqForSession(session_id);
  if (!seq.has_value()) {
    return rollback_on_fail(std::unexpected(std::move(seq.error())));
  }
  auto rec_id = impl_->AllocateRecordId(session_id, record_id_override);
  if (!rec_id.has_value()) {
    return rollback_on_fail(std::unexpected(std::move(rec_id.error())));
  }
  if (const Status st = impl_->InsertRecordInternal(
          session_id, *rec_id, parent_id, *seq, created_ms, record);
      !st.has_value()) {
    return rollback_on_fail(std::move(st));
  }

  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  return *rec_id;
}

Result<std::vector<std::string>> SqliteSessionStore::AppendBatch(
    std::string_view session_id, std::string_view initial_parent_id,
    std::span<const ConversationRecord> records) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (records.empty()) {
    return std::vector<std::string>{};
  }
  PIKE_TRY(impl_->EnsureWritableDb());
  const std::int64_t created_ms = detail::NowMs();

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::vector<std::string>> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  auto next_seq = impl_->NextSeqForSession(session_id);
  if (!next_seq.has_value()) {
    return rollback_on_fail(std::unexpected(std::move(next_seq.error())));
  }

  std::vector<std::string> ids;
  ids.reserve(records.size());
  std::int64_t seq = *next_seq;
  std::string current_parent{initial_parent_id};
  for (const ConversationRecord& record : records) {
    auto rec_id = impl_->AllocateRecordId(session_id, {});
    if (!rec_id.has_value()) {
      return rollback_on_fail(std::unexpected(std::move(rec_id.error())));
    }
    if (const Status st = impl_->InsertRecordInternal(
            session_id, *rec_id, current_parent, seq++, created_ms, record);
        !st.has_value()) {
      return rollback_on_fail(std::move(st));
    }
    current_parent = *rec_id;
    ids.push_back(std::move(*rec_id));
  }

  if (const Status st = ExecSql(impl_->db, "COMMIT;"); !st.has_value()) {
    return rollback_on_fail(std::move(st));
  }
  return ids;
}

Status SqliteSessionStore::UpdateActiveCursor(
    std::string_view session_id, std::string_view active_cursor_id) {
  if (impl_->db == nullptr && !impl_->persisted) {
    return Ok();
  }
  if (impl_->persisted) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::path{impl_->db_path}, ec) || ec) {
      return Ok();
    }
  }
  PIKE_TRY(impl_->EnsureWritableDb());
  StmtGuard g;
  if (sqlite3_prepare_v2(
          impl_->db,
          "UPDATE sessions SET active_cursor_id = ?1 WHERE session_id = ?2;",
          -1, &g.stmt, nullptr) != SQLITE_OK) {
    return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
  }
  sqlite3_bind_text(g.stmt, 1, active_cursor_id.data(),
                    static_cast<int>(active_cursor_id.size()), SQLITE_STATIC);
  sqlite3_bind_text(g.stmt, 2, session_id.data(),
                    static_cast<int>(session_id.size()), SQLITE_STATIC);
  if (sqlite3_step(g.stmt) != SQLITE_DONE) {
    return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
  }
  return Ok();
}

Result<std::vector<SessionSummary>> SqliteSessionStore::ListSessions(
    std::string_view workspace_filter) const {
  bool owns_temp = false;
  PIKE_ASSIGN_OR_RETURN(sqlite3 * rdb, impl_->BorrowReadableDb(owns_temp));
  const TempDbGuard guard{rdb, owns_temp};

  std::vector<SessionSummary> out;
  if (rdb == nullptr) {
    return out;
  }

  const std::string norm_ws = workspace_filter.empty()
                                  ? std::string{}
                                  : detail::NormalizePath(workspace_filter);

  const bool has_role_col = HasTableColumn(rdb, "agent_role");
  const bool has_wt_col = HasTableColumn(rdb, "worktree_path");
  const std::string role_expr = has_role_col ? "s.agent_role" : "'root'";
  const std::string wt_expr = has_wt_col ? "s.worktree_path" : "''";

  const std::string sql =
      "WITH filtered_sessions AS ("
      "  SELECT s.session_id, s.parent_session_id, s.workspace_root, s.title, "
      "         s.name, s.active_cursor_id, s.created_at_ms, "
      "s.updated_at_ms, " +
      role_expr + " AS agent_role, " + wt_expr +
      " AS worktree_path "
      "  FROM sessions s "
      "  WHERE (?1 = '' OR s.workspace_root = ?1)"
      "), "
      "record_agg AS ("
      "  SELECT r.session_id, "
      "         COUNT(*) AS record_count, "
      "         SUM(CASE WHEN r.kind IN ('user', 'assistant', 'tool_result', "
      "                                  'bash_execution') "
      "                  THEN 1 ELSE 0 END) AS message_count, "
      "         MIN(CASE WHEN r.kind = 'user' THEN r.seq END) AS "
      "first_user_seq "
      "  FROM records r "
      "  JOIN filtered_sessions fs ON fs.session_id = r.session_id "
      "  GROUP BY r.session_id"
      ") "
      "SELECT fs.session_id, fs.parent_session_id, fs.workspace_root, "
      "       fs.title, fs.name, fs.active_cursor_id, fs.created_at_ms, "
      "       fs.updated_at_ms, COALESCE(agg.record_count, 0), "
      "       COALESCE(agg.message_count, 0), COALESCE(MIN(fu.payload_json), "
      "''), "
      "       fs.agent_role, fs.worktree_path "
      "FROM filtered_sessions fs "
      "LEFT JOIN record_agg agg ON agg.session_id = fs.session_id "
      "LEFT JOIN records fu ON fu.session_id = fs.session_id "
      "                    AND fu.seq = agg.first_user_seq "
      "                    AND fu.kind = 'user' "
      "GROUP BY fs.session_id "
      "ORDER BY fs.updated_at_ms DESC, fs.created_at_ms DESC, "
      "         fs.session_id ASC;";

  StmtGuard g;
  if (sqlite3_prepare_v2(rdb, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
    return out;
  }
  sqlite3_bind_text(g.stmt, 1, norm_ws.data(), static_cast<int>(norm_ws.size()),
                    SQLITE_STATIC);

  while (sqlite3_step(g.stmt) == SQLITE_ROW) {
    const std::string sid = ColumnText(g.stmt, 0);
    const std::string parent_id = ColumnText(g.stmt, 1);
    const std::string ws = ColumnText(g.stmt, 2);
    SessionSummary summary;
    summary.session_id = sid;
    summary.path = impl_->MakeLocator(sid);
    summary.cwd = ws;
    summary.parent_session_path = impl_->FormatParentLocator(parent_id);
    summary.title = ColumnText(g.stmt, 3);
    summary.name = ColumnText(g.stmt, 4);
    summary.active_record_id = ColumnText(g.stmt, 5);
    summary.created_ms = sqlite3_column_int64(g.stmt, 6);
    summary.updated_ms = sqlite3_column_int64(g.stmt, 7);
    summary.record_count =
        static_cast<std::size_t>(sqlite3_column_int64(g.stmt, 8));
    summary.message_count =
        static_cast<std::size_t>(sqlite3_column_int64(g.stmt, 9));
    summary.agent_role = ColumnText(g.stmt, 11);
    if (summary.agent_role.empty()) {
      summary.agent_role = "root";
    }
    summary.worktree_path = ColumnText(g.stmt, 12);

    const std::string first_user_json = ColumnText(g.stmt, 10);
    if (!first_user_json.empty()) {
      if (auto first_msg =
              detail::ExtractFirstUserMessageTitle(first_user_json);
          first_msg.has_value()) {
        summary.first_message = std::move(*first_msg);
      }
    }
    if (summary.title.empty()) {
      summary.title =
          !summary.name.empty() ? summary.name : summary.first_message;
    }
    out.push_back(std::move(summary));
  }

  detail::SortSummaries(out);
  return out;
}

Result<SessionSnapshot> SqliteSessionStore::LoadSession(
    std::string_view session_id_or_locator) {
  if (session_id_or_locator.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }

  if (session_id_or_locator.ends_with(".jsonl")) {
    PIKE_ASSIGN_OR_RETURN(std::string imported_locator,
                          ImportJsonlFile(session_id_or_locator));
    return LoadSession(imported_locator);
  }

  if (const auto split = SplitSessionLocator(session_id_or_locator);
      split.has_value() && impl_->persisted &&
      !detail::PathsEqual(split->first, impl_->db_path)) {
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore other,
                          SqliteSessionStore::Open(split->first, impl_->cwd));
    return other.LoadSession(split->second);
  }

  const std::string target = ExtractSessionIdPart(session_id_or_locator);

  bool owns_temp = false;
  PIKE_ASSIGN_OR_RETURN(sqlite3 * rdb, impl_->BorrowReadableDb(owns_temp));
  const TempDbGuard guard{rdb, owns_temp};

  if (rdb == nullptr) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_locator} + "' does not exist");
  }

  std::string matched_id;
  std::string parent_id;
  std::string ws;
  std::string title;
  std::string name;
  std::string active_cursor;
  std::string agent_role = "root";
  std::string worktree_path;
  std::int64_t created_ms = 0;
  std::int64_t updated_ms = 0;

  {
    const bool has_role_col = HasTableColumn(rdb, "agent_role");
    const bool has_wt_col = HasTableColumn(rdb, "worktree_path");
    const std::string role_expr = has_role_col ? "agent_role" : "'root'";
    const std::string wt_expr = has_wt_col ? "worktree_path" : "''";
    const std::string query_sql =
        "SELECT session_id, parent_session_id, workspace_root, title, "
        "name, active_cursor_id, created_at_ms, updated_at_ms, " +
        role_expr + ", " + wt_expr +
        " FROM sessions WHERE session_id = ?1 OR "
        "session_id LIKE (?2 || '%') ESCAPE '\\' "
        "ORDER BY CASE WHEN session_id = ?1 THEN 0 ELSE 1 END, "
        "updated_at_ms DESC LIMIT 1;";
    StmtGuard g;
    if (sqlite3_prepare_v2(rdb, query_sql.c_str(), -1, &g.stmt, nullptr) !=
        SQLITE_OK) {
      return Fail(ErrorCode::kNotFound, "session '" +
                                            std::string{session_id_or_locator} +
                                            "' does not exist");
    }
    // Prefix matching treats the id literally: `\`, `%`, and `_` in the
    // requested id never act as LIKE wildcards.
    std::string like_prefix;
    like_prefix.reserve(target.size());
    for (const char ch : target) {
      if (ch == '\\' || ch == '%' || ch == '_') {
        like_prefix.push_back('\\');
      }
      like_prefix.push_back(ch);
    }
    sqlite3_bind_text(g.stmt, 1, target.data(), static_cast<int>(target.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 2, like_prefix.data(),
                      static_cast<int>(like_prefix.size()), SQLITE_STATIC);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) {
      return Fail(ErrorCode::kNotFound, "session '" +
                                            std::string{session_id_or_locator} +
                                            "' does not exist");
    }
    matched_id = ColumnText(g.stmt, 0);
    parent_id = ColumnText(g.stmt, 1);
    ws = ColumnText(g.stmt, 2);
    title = ColumnText(g.stmt, 3);
    name = ColumnText(g.stmt, 4);
    active_cursor = ColumnText(g.stmt, 5);
    created_ms = sqlite3_column_int64(g.stmt, 6);
    updated_ms = sqlite3_column_int64(g.stmt, 7);
    agent_role = ColumnText(g.stmt, 8);
    if (agent_role.empty()) {
      agent_role = "root";
    }
    worktree_path = ColumnText(g.stmt, 9);
  }

  SessionSnapshot snap;
  snap.header = SessionHeader{
      .version = 1,
      .id = matched_id,
      .timestamp = detail::FormatIsoTimestampMs(created_ms),
      .cwd = ws,
      .parent_session = impl_->FormatParentLocator(parent_id),
      .agent_role = agent_role,
      .worktree_path = worktree_path,
      .name = name,
  };
  snap.summary = SessionSummary{
      .session_id = matched_id,
      .path = impl_->MakeLocator(matched_id),
      .cwd = ws,
      .parent_session_path = impl_->FormatParentLocator(parent_id),
      .agent_role = agent_role,
      .worktree_path = worktree_path,
      .created_ms = created_ms,
      .updated_ms = updated_ms,
      .active_record_id = active_cursor,
      .name = name,
      .title = title,
  };

  {
    StmtGuard g;
    if (sqlite3_prepare_v2(
            rdb,
            "SELECT record_id, parent_id, seq, kind, payload_json, "
            "created_at_ms "
            "FROM records WHERE session_id = ?1 ORDER BY seq ASC;",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(rdb));
    }
    sqlite3_bind_text(g.stmt, 1, matched_id.data(),
                      static_cast<int>(matched_id.size()), SQLITE_STATIC);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
      const std::string rid = ColumnText(g.stmt, 0);
      const std::string pid = ColumnText(g.stmt, 1);
      const std::int64_t seq = sqlite3_column_int64(g.stmt, 2);
      const std::string kind = ColumnText(g.stmt, 3);
      const std::string payload = ColumnText(g.stmt, 4);
      const std::int64_t rec_ms = sqlite3_column_int64(g.stmt, 5);

      PIKE_ASSIGN_OR_RETURN(ConversationRecord decoded,
                            detail::DecodeRecordPayloadJson(kind, payload));
      if (snap.summary.first_message.empty()) {
        if (const auto* u = std::get_if<UserPromptRecord>(&decoded)) {
          snap.summary.first_message = detail::SanitizeSessionName(u->text);
        }
      }
      if (detail::IsCountedMessageKind(kind)) {
        ++snap.summary.message_count;
      }
      snap.records.push_back(StoredRecord{
          .id = rid,
          .parent_id = pid,
          .seq = seq,
          .timestamp = detail::FormatIsoTimestampMs(rec_ms),
          .created_at_ms = rec_ms,
          .record = std::move(decoded),
      });
    }
  }
  snap.summary.record_count = snap.records.size();
  if (snap.summary.active_record_id.empty() && !snap.records.empty()) {
    snap.summary.active_record_id = snap.records.back().id;
  }
  return snap;
}

Result<std::string> SqliteSessionStore::ForkSession(
    std::string_view source_id_or_locator, std::string_view new_cwd,
    std::string_view explicit_new_id) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot src, LoadSession(source_id_or_locator));

  std::unordered_map<std::string_view, const StoredRecord*> by_id;
  for (const StoredRecord& r : src.records) {
    by_id.emplace(r.id, &r);
  }
  std::vector<const StoredRecord*> lineage;
  std::string_view cur = src.summary.active_record_id;
  while (!cur.empty() && lineage.size() < src.records.size()) {
    const auto it = by_id.find(cur);
    if (it == by_id.end()) {
      break;
    }
    lineage.push_back(it->second);
    cur = it->second->parent_id;
  }
  std::reverse(lineage.begin(), lineage.end());

  std::vector<std::pair<std::string, ConversationRecord>> slice;
  slice.reserve(lineage.size());
  for (const StoredRecord* r : lineage) {
    slice.emplace_back(r->id, r->record);
  }

  SessionHeader forked_hdr = src.header;
  if (!new_cwd.empty()) {
    forked_hdr.cwd = detail::NormalizePath(new_cwd);
  }
  std::unordered_map<std::string, std::pair<std::string, std::string>>
      empty_labels;
  return CreateBranchedSession(forked_hdr, src.summary.path, slice,
                               empty_labels, explicit_new_id);
}

Result<std::string> SqliteSessionStore::CreateBranchedSession(
    const SessionHeader& source_header, std::string_view parent_locator,
    std::span<const std::pair<std::string, ConversationRecord>> entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        labels,
    std::string_view explicit_new_id) {
  PIKE_TRY(impl_->EnsureWritableDb());
  const std::string new_id = explicit_new_id.empty()
                                 ? detail::GenerateSessionId()
                                 : std::string{explicit_new_id};
  const std::int64_t now_ms = detail::NowMs();
  const std::string ws = source_header.cwd.empty()
                             ? impl_->cwd
                             : detail::NormalizePath(source_header.cwd);
  const std::string parent_id = impl_->NormalizeParentId(parent_locator);
  const std::string_view role =
      source_header.agent_role.empty()
          ? std::string_view{"root"}
          : std::string_view{source_header.agent_role};
  const std::string_view wt = source_header.worktree_path;

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::string> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  {
    StmtGuard g;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO sessions(session_id, parent_session_id, "
            "agent_role, workspace_root, worktree_path, title, name, "
            "active_cursor_id, created_at_ms, updated_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, ?5, '', '', '', ?6, ?6);",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
    sqlite3_bind_text(g.stmt, 1, new_id.data(), static_cast<int>(new_id.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 2, parent_id.data(),
                      static_cast<int>(parent_id.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 3, role.data(), static_cast<int>(role.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 4, ws.data(), static_cast<int>(ws.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 5, wt.data(), static_cast<int>(wt.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(g.stmt, 6, now_ms);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
  }

  std::int64_t seq = 1;
  std::string prev_id;
  for (const auto& [orig_id, rec] : entries) {
    if (std::holds_alternative<LabelRecord>(rec)) {
      continue;
    }
    const std::string rid =
        orig_id.empty() ? detail::GenerateShortHexId() : orig_id;
    if (const Status st = impl_->InsertRecordInternal(new_id, rid, prev_id,
                                                      seq++, now_ms, rec);
        !st.has_value()) {
      return rollback_on_fail(std::move(st));
    }
    prev_id = rid;
  }

  for (const auto& [target_id, lbl_pair] : labels) {
    bool in_slice = false;
    for (const auto& [orig_id, _] : entries) {
      if (orig_id == target_id) {
        in_slice = true;
        break;
      }
    }
    if (!in_slice || lbl_pair.first.empty()) {
      continue;
    }
    const std::string rid = detail::GenerateShortHexId();
    const ConversationRecord lrec =
        LabelRecord{.target_id = target_id, .label = lbl_pair.first};
    if (const Status st = impl_->InsertRecordInternal(new_id, rid, prev_id,
                                                      seq++, now_ms, lrec);
        !st.has_value()) {
      return rollback_on_fail(std::move(st));
    }
    prev_id = rid;
  }

  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  return impl_->MakeLocator(new_id);
}

Result<std::string> SqliteSessionStore::CloneSession(
    const SessionHeader& source_header, std::string_view parent_locator,
    std::span<const StoredRecord> all_records,
    std::string_view active_cursor_id) {
  PIKE_TRY(impl_->EnsureWritableDb());
  const std::string new_id = detail::GenerateSessionId();
  const std::int64_t now_ms = detail::NowMs();
  const std::string ws = source_header.cwd.empty()
                             ? impl_->cwd
                             : detail::NormalizePath(source_header.cwd);
  const std::string parent_id = impl_->NormalizeParentId(parent_locator);
  const std::string_view role =
      source_header.agent_role.empty()
          ? std::string_view{"root"}
          : std::string_view{source_header.agent_role};
  const std::string_view wt = source_header.worktree_path;

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::string> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  {
    StmtGuard g;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO sessions(session_id, parent_session_id, "
            "agent_role, workspace_root, worktree_path, title, name, "
            "active_cursor_id, created_at_ms, updated_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?6, '', ?7, ?7);",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
    sqlite3_bind_text(g.stmt, 1, new_id.data(), static_cast<int>(new_id.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 2, parent_id.data(),
                      static_cast<int>(parent_id.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 3, role.data(), static_cast<int>(role.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 4, ws.data(), static_cast<int>(ws.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 5, wt.data(), static_cast<int>(wt.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 6, source_header.name.data(),
                      static_cast<int>(source_header.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(g.stmt, 7, now_ms);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
  }

  std::int64_t seq = 1;
  for (const StoredRecord& rec : all_records) {
    if (const Status st = impl_->InsertRecordInternal(
            new_id, rec.id, rec.parent_id, seq++, now_ms, rec.record);
        !st.has_value()) {
      return rollback_on_fail(std::move(st));
    }
  }
  if (!active_cursor_id.empty()) {
    StmtGuard up;
    if (sqlite3_prepare_v2(
            impl_->db,
            "UPDATE sessions SET active_cursor_id = ?1 WHERE session_id = ?2;",
            -1, &up.stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(up.stmt, 1, active_cursor_id.data(),
                        static_cast<int>(active_cursor_id.size()),
                        SQLITE_STATIC);
      sqlite3_bind_text(up.stmt, 2, new_id.data(),
                        static_cast<int>(new_id.size()), SQLITE_STATIC);
      (void)sqlite3_step(up.stmt);
    }
  }

  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  return impl_->MakeLocator(new_id);
}

Status SqliteSessionStore::DeleteSession(
    std::string_view session_id_or_locator) {
  const std::string sid = ExtractSessionIdPart(session_id_or_locator);
  if (sid.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (impl_->persisted) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::path{impl_->db_path}, ec) || ec) {
      return Fail(ErrorCode::kNotFound, "session '" + sid + "' does not exist");
    }
  }
  PIKE_TRY(impl_->EnsureWritableDb());
  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  {
    StmtGuard fts;
    if (sqlite3_prepare_v2(impl_->db,
                           "DELETE FROM records_fts WHERE session_id = ?1;", -1,
                           &fts.stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(fts.stmt, 1, sid.data(), static_cast<int>(sid.size()),
                        SQLITE_STATIC);
      (void)sqlite3_step(fts.stmt);
    }
  }
  int changes = 0;
  {
    StmtGuard g;
    if (sqlite3_prepare_v2(impl_->db,
                           "DELETE FROM sessions WHERE session_id = ?1;", -1,
                           &g.stmt, nullptr) != SQLITE_OK) {
      (void)ExecSql(impl_->db, "ROLLBACK;");
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
    }
    sqlite3_bind_text(g.stmt, 1, sid.data(), static_cast<int>(sid.size()),
                      SQLITE_STATIC);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
      (void)ExecSql(impl_->db, "ROLLBACK;");
      return Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db));
    }
    changes = sqlite3_changes(impl_->db);
  }
  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  if (changes == 0) {
    return Fail(ErrorCode::kNotFound, "session '" + sid + "' does not exist");
  }
  return Ok();
}

Status SqliteSessionStore::RenameSession(std::string_view session_id_or_locator,
                                         std::string_view new_name) {
  const std::string sid = ExtractSessionIdPart(session_id_or_locator);
  const std::string sanitized = detail::SanitizeSessionName(new_name);
  if (sid.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (sanitized.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session name must not be empty or whitespace");
  }
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, LoadSession(sid));
  PIKE_ASSIGN_OR_RETURN(std::string rec_id,
                        Append(snap.header.id, snap.summary.active_record_id,
                               SessionInfoRecord{.name = sanitized}));
  (void)rec_id;
  return Ok();
}

Result<std::vector<SessionSearchHit>> SqliteSessionStore::SearchSessions(
    std::string_view query, std::string_view workspace_filter,
    std::size_t limit) const {
  bool owns_temp = false;
  PIKE_ASSIGN_OR_RETURN(sqlite3 * rdb, impl_->BorrowReadableDb(owns_temp));
  const TempDbGuard guard{rdb, owns_temp};

  std::vector<SessionSearchHit> hits;
  if (rdb == nullptr || limit == 0) {
    return hits;
  }

  const std::string fts_and = BuildSafeFtsQuery(query, /*join_or=*/false);
  if (fts_and.empty()) {
    return hits;
  }

  const std::string norm_ws = workspace_filter.empty()
                                  ? std::string{}
                                  : detail::NormalizePath(workspace_filter);

  auto run_fts = [&](const std::string& fts_expr) {
    const char* sql = R"SQL(
SELECT
  records_fts.session_id,
  records_fts.record_id,
  s.title,
  s.workspace_root,
  records_fts.kind,
  snippet(records_fts, 3, '[', ']', '...', 24),
  r.created_at_ms,
  bm25(records_fts)
FROM records_fts
JOIN sessions s ON s.session_id = records_fts.session_id
JOIN records r ON r.session_id = records_fts.session_id
              AND r.record_id = records_fts.record_id
WHERE records_fts MATCH ?1
  AND (?3 = '' OR s.workspace_root = ?3)
ORDER BY bm25(records_fts) ASC, r.created_at_ms DESC
LIMIT ?2;
)SQL";
    StmtGuard g;
    if (sqlite3_prepare_v2(rdb, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
      return;
    }
    sqlite3_bind_text(g.stmt, 1, fts_expr.data(),
                      static_cast<int>(fts_expr.size()), SQLITE_STATIC);
    sqlite3_bind_int64(g.stmt, 2, static_cast<std::int64_t>(limit));
    sqlite3_bind_text(g.stmt, 3, norm_ws.data(),
                      static_cast<int>(norm_ws.size()), SQLITE_STATIC);
    while (sqlite3_step(g.stmt) == SQLITE_ROW && hits.size() < limit) {
      hits.push_back(SessionSearchHit{
          .session_id = ColumnText(g.stmt, 0),
          .record_id = ColumnText(g.stmt, 1),
          .title = ColumnText(g.stmt, 2),
          .workspace_root = ColumnText(g.stmt, 3),
          .kind = ColumnText(g.stmt, 4),
          .snippet = ColumnText(g.stmt, 5),
          .created_at_ms = sqlite3_column_int64(g.stmt, 6),
          .score = -sqlite3_column_double(g.stmt, 7),
      });
    }
  };

  run_fts(fts_and);
  if (hits.empty()) {
    const std::string fts_or = BuildSafeFtsQuery(query, /*join_or=*/true);
    if (!fts_or.empty() && fts_or != fts_and) {
      run_fts(fts_or);
    }
  }
  return hits;
}

Result<std::string> SqliteSessionStore::ExportToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view active_cursor_id, std::string_view default_cwd,
    std::string_view output_path) {
  return detail::ExportSnapshotToJsonlFile(header, records, active_cursor_id,
                                           default_cwd, output_path);
}

Result<SessionSnapshot> SqliteSessionStore::ParseJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  return detail::ParseSnapshotFromJsonlFile(input_path, fallback_cwd);
}

Result<std::string> SqliteSessionStore::ImportJsonlFile(
    std::string_view input_path) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed,
                        ParseJsonlFile(input_path, impl_->cwd));
  PIKE_TRY(impl_->EnsureWritableDb());

  std::string sid = parsed.header.id;
  {
    StmtGuard check;
    if (sqlite3_prepare_v2(impl_->db,
                           "SELECT 1 FROM sessions WHERE session_id = ?1;", -1,
                           &check.stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(check.stmt, 1, sid.data(), static_cast<int>(sid.size()),
                        SQLITE_STATIC);
      if (sqlite3_step(check.stmt) == SQLITE_ROW) {
        sid = detail::GenerateSessionId();
      }
    }
  }

  PIKE_TRY(ExecSql(impl_->db, "BEGIN IMMEDIATE TRANSACTION;"));
  auto rollback_on_fail = [&](Status st) -> Result<std::string> {
    (void)ExecSql(impl_->db, "ROLLBACK;");
    return std::unexpected(std::move(st.error()));
  };

  {
    StmtGuard g;
    if (sqlite3_prepare_v2(
            impl_->db,
            "INSERT INTO sessions(session_id, parent_session_id, "
            "agent_role, workspace_root, worktree_path, title, name, "
            "active_cursor_id, created_at_ms, updated_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
    const std::string parent_id =
        impl_->NormalizeParentId(parsed.header.parent_session);
    const std::string ws = parsed.header.cwd.empty()
                               ? impl_->cwd
                               : detail::NormalizePath(parsed.header.cwd);
    const std::string_view role =
        parsed.header.agent_role.empty()
            ? std::string_view{"root"}
            : std::string_view{parsed.header.agent_role};
    const std::string_view wt = parsed.header.worktree_path;
    sqlite3_bind_text(g.stmt, 1, sid.data(), static_cast<int>(sid.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 2, parent_id.data(),
                      static_cast<int>(parent_id.size()), SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 3, role.data(), static_cast<int>(role.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 4, ws.data(), static_cast<int>(ws.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 5, wt.data(), static_cast<int>(wt.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 6, parsed.summary.title.data(),
                      static_cast<int>(parsed.summary.title.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 7, parsed.header.name.data(),
                      static_cast<int>(parsed.header.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(g.stmt, 8, parsed.summary.active_record_id.data(),
                      static_cast<int>(parsed.summary.active_record_id.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(g.stmt, 9, parsed.summary.created_ms);
    sqlite3_bind_int64(g.stmt, 10, parsed.summary.updated_ms);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
      return rollback_on_fail(
          Fail(ErrorCode::kIoError, sqlite3_errmsg(impl_->db)));
    }
  }

  std::int64_t seq = 1;
  for (const StoredRecord& rec : parsed.records) {
    if (const Status st = impl_->InsertRecordInternal(
            sid, rec.id, rec.parent_id, seq++, rec.created_at_ms, rec.record);
        !st.has_value()) {
      return rollback_on_fail(std::move(st));
    }
  }

  if (!parsed.summary.active_record_id.empty()) {
    StmtGuard up;
    if (sqlite3_prepare_v2(
            impl_->db,
            "UPDATE sessions SET active_cursor_id = ?1 WHERE session_id = ?2;",
            -1, &up.stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(
          up.stmt, 1, parsed.summary.active_record_id.data(),
          static_cast<int>(parsed.summary.active_record_id.size()),
          SQLITE_STATIC);
      sqlite3_bind_text(up.stmt, 2, sid.data(), static_cast<int>(sid.size()),
                        SQLITE_STATIC);
      (void)sqlite3_step(up.stmt);
    }
  }

  PIKE_TRY(ExecSql(impl_->db, "COMMIT;"));
  return impl_->MakeLocator(sid);
}

}  // namespace pike::session
