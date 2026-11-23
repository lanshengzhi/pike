#include "SessionCoordinatorImpl.hpp"

#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "JournalWriter.hpp"
#include "SessionHtmlExport.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

Result<ConversationHistory> OpenSessionModeOpen(JournalWriter& journal,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + spec.session_arg + "' does not exist");
  }
  std::error_code ec;
  const bool exists = std::filesystem::exists(resolved.path, ec) && !ec;
  const bool empty_file =
      exists && std::filesystem::file_size(resolved.path, ec) == 0 && !ec;
  if (resolved.kind == ResolvedSessionPath::Kind::kPath &&
      (!exists || empty_file)) {
    return ConversationHistory::Create(journal, spec.name, spec.session_id, {},
                                       resolved.path);
  }
  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(journal, resolved.path));
  if (!spec.fork_record_id.empty()) {
    PIKE_TRY(history.Fork(spec.fork_record_id));
  }
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionModeFork(JournalWriter& journal,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "--fork requires a session path or id");
  }
  if (!spec.session_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        auto existing,
        FindSessionByExactId(spec.session_id, spec.cwd, journal.session_dir()));
    if (existing.has_value()) {
      return Fail(ErrorCode::kAlreadyExists,
                  "session already exists with id '" + spec.session_id + "'");
    }
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "no session found matching '" + spec.session_arg + "'");
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string forked_file,
      journal.ForkSessionFile(resolved.path, spec.cwd, spec.session_id));
  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(journal, forked_file));
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionHistory(JournalWriter& journal,
                                               const SessionOpenSpec& spec) {
  switch (spec.mode) {
    case SessionOpenSpec::Mode::kNew:
      return ConversationHistory::Create(journal, spec.name, spec.session_id);
    case SessionOpenSpec::Mode::kContinue: {
      PIKE_ASSIGN_OR_RETURN(
          auto most_recent,
          FindMostRecentSession(spec.cwd, journal.session_dir()));
      if (!most_recent.has_value()) {
        return ConversationHistory::Create(journal, spec.name, spec.session_id);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(journal, *most_recent));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kOpen:
      return OpenSessionModeOpen(journal, spec);
    case SessionOpenSpec::Mode::kFork:
      return OpenSessionModeFork(journal, spec);
    case SessionOpenSpec::Mode::kSessionId: {
      if (spec.session_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--session-id requires a valid session id");
      }
      PIKE_ASSIGN_OR_RETURN(auto existing,
                            FindSessionByExactId(spec.session_id, spec.cwd,
                                                 journal.session_dir()));
      if (!existing.has_value()) {
        return ConversationHistory::Create(journal, spec.name, spec.session_id);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(journal, *existing));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kInMemory:
      return ConversationHistory::Create(journal, spec.name, spec.session_id);
  }
  return ConversationHistory::Create(journal, spec.name, spec.session_id);
}

}  // namespace

void SessionCoordinator::Impl::PublishSessionReplaced(
    std::string reason, std::string forked_editor_text) {
  adapter.SetSessionAffinity(history.session_id());
  const SessionContextSettings ctx = history.ContextSettings();
  const std::string effective_provider =
      !ctx.provider.empty() ? ctx.provider : config.provider;
  const std::string effective_model =
      !ctx.model_id.empty() ? ctx.model_id : config.model;
  const std::string effective_thinking =
      !ctx.thinking_level.empty() && ctx.thinking_level != "off"
          ? ctx.thinking_level
          : std::string{pike::ai::ThinkingLevelName(config.thinking)};
  Publish(SessionReplaced{
      .reason = std::move(reason),
      .session_id = std::string{history.session_id()},
      .session_timestamp = history.header().timestamp,
      .session_file = std::string{history.session_file()},
      .session_dir = owned != nullptr
                         ? std::string{owned->journal.session_dir()}
                         : std::string{},
      .cwd = std::string{history.cwd()},
      .parent_session = std::string{history.parent_session()},
      .session_name = history.SessionName(),
      .provider = effective_provider,
      .model = effective_model,
      .thinking_level = effective_thinking,
      .persisted = owned != nullptr && owned->journal.is_persisted(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = detail::ProjectLineage(history.LineageIds()),
      .records = detail::ProjectRecords(history),
      .labels = detail::ProjectLabels(history),
      .forked_editor_text = std::move(forked_editor_text),
  });
  SyncActiveToolsFromHistory();
}

Result<void> SessionCoordinator::Impl::SubmitNewSession(
    const NewSession& command) {
  if (owned != nullptr) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                          ConversationHistory::Create(
                              owned->journal, command.name, command.session_id,
                              command.parent_session));
    owned->history = std::move(next);
  } else {
    std::string id = command.session_id.empty() ? detail::GenerateSessionId()
                                                : command.session_id;
    history = ConversationHistory{std::move(id)};
    if (!command.name.empty()) {
      PIKE_TRY(history.Append(SessionInfoRecord{.name = command.name}));
    }
  }
  PublishSessionReplaced("new");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResumeSession(
    const ResumeSession& command) {
  if (command.session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (owned == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume persisted sessions on a detached history");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(command.session_path_or_id, owned->journal.cwd(),
                         owned->journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + command.session_path_or_id + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(
      ConversationHistory loaded,
      ConversationHistory::Load(owned->journal, resolved.path));
  owned->history = std::move(loaded);
  PublishSessionReplaced("resume");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitForkSession(
    const ForkSession& command) {
  std::string target_leaf_id;
  std::string forked_editor_text;
  if (command.entry_id.empty()) {
    target_leaf_id = std::string{history.active_cursor()};
  } else {
    const HistoryEntry* selected = history.Find(command.entry_id);
    if (selected == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "entry '" + command.entry_id + "' not found for forking");
    }
    if (command.at_entry) {
      target_leaf_id = selected->id;
    } else {
      const auto* user = std::get_if<UserPromptRecord>(&selected->record);
      if (user == nullptr) {
        return Fail(ErrorCode::kInvalidArgument,
                    "entry '" + command.entry_id +
                        "' is not a user message for before-entry forking");
      }
      target_leaf_id = selected->parent_id;
      forked_editor_text = user->text;
    }
  }

  const std::string previous_file{history.session_file()};
  std::vector<HistoryEntry> branch_entries;
  if (!target_leaf_id.empty()) {
    for (const HistoryEntry* entry : history.BranchLineage(target_leaf_id)) {
      branch_entries.push_back(*entry);
    }
  }

  if (owned != nullptr && owned->journal.is_persisted()) {
    if (target_leaf_id.empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(owned->journal, {}, {}, previous_file));
      owned->history = std::move(next);
    } else {
      PIKE_ASSIGN_OR_RETURN(std::string forked_path,
                            owned->journal.CreateBranchedSessionFile(
                                history.header(), previous_file, branch_entries,
                                history.ResolvedLabels()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(owned->journal, forked_path));
      owned->history = std::move(loaded);
    }
  } else {
    // In-memory / borrowed fork: build a new session with fresh id and the
    // retained branch path.
    ConversationHistory next{detail::GenerateSessionId()};
    for (const HistoryEntry& entry : branch_entries) {
      if (std::holds_alternative<LabelRecord>(entry.record)) {
        continue;
      }
      PIKE_TRY(next.Append(entry.record));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("fork", std::move(forked_editor_text));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCloneSession(
    const CloneSession& /*command*/) {
  const std::string previous_file{history.session_file()};
  const std::string previous_cursor{history.active_cursor()};

  if (owned != nullptr && owned->journal.is_persisted()) {
    if (history.entries().empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(owned->journal, history.SessionName(), {},
                                      previous_file));
      owned->history = std::move(next);
    } else {
      PIKE_ASSIGN_OR_RETURN(
          std::string cloned_path,
          owned->journal.CloneSessionFile(history.header(), previous_file,
                                          history.entries()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(owned->journal, cloned_path));
      if (!previous_cursor.empty() && loaded.Find(previous_cursor) != nullptr) {
        PIKE_TRY(loaded.MoveCursor(previous_cursor));
      }
      owned->history = std::move(loaded);
    }
  } else {
    ConversationHistory next{detail::GenerateSessionId()};
    for (const HistoryEntry& entry : history.entries()) {
      PIKE_TRY(next.Append(entry.record));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("clone");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitImportSession(
    const ImportSession& command) {
  if (command.input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "import path must not be empty");
  }
  if (owned != nullptr) {
    PIKE_ASSIGN_OR_RETURN(std::string imported_path,
                          owned->journal.ImportSessionFile(command.input_path));
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(owned->journal, imported_path));
    owned->history = std::move(loaded);
  } else {
    PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                          LoadSessionFile(command.input_path, history.cwd()));
    ConversationHistory next{snap.header.id};
    for (StoredRecord& rec : snap.records) {
      PIKE_TRY(next.Append(std::move(rec.record)));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("import");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitExportSession(
    const ExportSession& command) {
  const bool as_jsonl = command.format == SessionExportFormat::kJsonl ||
                        (command.format == SessionExportFormat::kAuto &&
                         command.output_path.ends_with(".jsonl"));
  const std::string_view export_cwd =
      owned != nullptr ? owned->journal.cwd() : history.cwd();

  if (as_jsonl) {
    std::vector<HistoryEntry> branch;
    for (const HistoryEntry* e : history.ActiveLineage()) {
      branch.push_back(*e);
    }
    PIKE_ASSIGN_OR_RETURN(std::string written,
                          ExportBranchToJsonl(history.header(), branch,
                                              export_cwd, command.output_path));
    Publish(SessionExported{.format = "jsonl", .output_path = written});
    return Ok();
  }

  PIKE_ASSIGN_OR_RETURN(
      std::string written,
      ExportSessionToHtml(history.header(), history.entries(),
                          history.active_cursor(), config.system_prompt,
                          export_cwd, command.output_path,
                          command.theme_colors));
  Publish(SessionExported{.format = "html", .output_path = written});
  return Ok();
}

Result<std::unique_ptr<SessionCoordinator>> SessionCoordinator::Open(
    pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
    pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec) {
  if (!spec.session_id.empty() && !IsValidSessionId(spec.session_id)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Session id must be non-empty, contain only alphanumeric characters, "
        "'-', '_', and '.', and start and end with an alphanumeric character");
  }

  std::unique_ptr<Impl::Owned> owned;
  if (spec.mode == SessionOpenSpec::Mode::kInMemory) {
    JournalWriter journal = JournalWriter::InMemory(spec.cwd);
    owned = std::make_unique<Impl::Owned>(
        Impl::Owned{.journal = std::move(journal)});
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          ConversationHistory::Create(owned->journal, spec.name,
                                                      spec.session_id));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string dir,
                          ResolveSessionDir(spec.session_dir, spec.cwd));
    PIKE_ASSIGN_OR_RETURN(JournalWriter journal,
                          JournalWriter::Open(dir, spec.cwd));
    owned = std::make_unique<Impl::Owned>(
        Impl::Owned{.journal = std::move(journal)});
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          OpenSessionHistory(owned->journal, spec));
  }

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::unique_ptr<SessionCoordinator>{
      new SessionCoordinator(std::move(impl))};
}

}  // namespace pike::session
