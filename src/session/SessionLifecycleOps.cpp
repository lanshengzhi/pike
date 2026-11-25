#include "SessionCoordinatorImpl.hpp"

#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

Result<ConversationHistory> OpenSessionModeOpen(SqliteSessionStore& store,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (spec.session_arg.ends_with(".jsonl")) {
    PIKE_ASSIGN_OR_RETURN(std::string imported,
                          store.ImportJsonlFile(spec.session_arg));
    PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                          ConversationHistory::Load(store, imported));
    if (!spec.fork_record_id.empty()) {
      PIKE_TRY(history.Fork(spec.fork_record_id));
    }
    if (!spec.name.empty()) {
      PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
    }
    return history;
  }

  if (!store.is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                          ConversationHistory::Load(store, spec.session_arg));
    if (!spec.fork_record_id.empty()) {
      PIKE_TRY(history.Fork(spec.fork_record_id));
    }
    if (!spec.name.empty()) {
      PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
    }
    return history;
  }

  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, store.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + spec.session_arg + "' does not exist");
  }
  if (resolved.kind == ResolvedSessionPath::Kind::kPath) {
    PIKE_ASSIGN_OR_RETURN(std::string imported,
                          store.ImportJsonlFile(resolved.path));
    PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                          ConversationHistory::Load(store, imported));
    if (!spec.fork_record_id.empty()) {
      PIKE_TRY(history.Fork(spec.fork_record_id));
    }
    if (!spec.name.empty()) {
      PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
    }
    return history;
  }

  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(store, resolved.path));
  if (!spec.fork_record_id.empty()) {
    PIKE_TRY(history.Fork(spec.fork_record_id));
  }
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionModeFork(SqliteSessionStore& store,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "--fork requires a session path or id");
  }
  if (!spec.session_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        auto existing,
        FindSessionByExactId(spec.session_id, spec.cwd, store.session_dir()));
    if (existing.has_value()) {
      return Fail(ErrorCode::kAlreadyExists,
                  "session already exists with id '" + spec.session_id + "'");
    }
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, store.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "no session found matching '" + spec.session_arg + "'");
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string forked_locator,
      store.ForkSession(resolved.path, spec.cwd, spec.session_id));
  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(store, forked_locator));
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionHistory(
    SqliteSessionStore& store, const SessionOpenSpec& spec,
    std::string_view session_dir_arg) {
  switch (spec.mode) {
    case SessionOpenSpec::Mode::kNew:
      return ConversationHistory::Create(store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd,
                                         spec.agent_role, spec.worktree_path);
    case SessionOpenSpec::Mode::kContinue: {
      PIKE_ASSIGN_OR_RETURN(auto most_recent,
                            FindMostRecentSession(spec.cwd, session_dir_arg));
      if (!most_recent.has_value()) {
        return ConversationHistory::Create(store, spec.name, spec.session_id,
                                           spec.parent_session_id, spec.cwd,
                                           spec.agent_role, spec.worktree_path);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(store, *most_recent));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kOpen:
      return OpenSessionModeOpen(store, spec);
    case SessionOpenSpec::Mode::kFork:
      return OpenSessionModeFork(store, spec);
    case SessionOpenSpec::Mode::kSessionId: {
      if (spec.session_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--session-id requires a valid session id");
      }
      PIKE_ASSIGN_OR_RETURN(
          auto existing,
          FindSessionByExactId(spec.session_id, spec.cwd, session_dir_arg));
      if (!existing.has_value()) {
        // --session-id names one exact session: a prefix match on another
        // session must never be hijacked, so only an exact id resumes.
        if (auto direct = store.LoadSession(spec.session_id);
            direct.has_value() && direct->header.id == spec.session_id) {
          PIKE_ASSIGN_OR_RETURN(
              ConversationHistory history,
              ConversationHistory::Load(store, spec.session_id));
          if (!spec.name.empty()) {
            PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
          }
          return history;
        }
        return ConversationHistory::Create(store, spec.name, spec.session_id,
                                           spec.parent_session_id, spec.cwd,
                                           spec.agent_role, spec.worktree_path);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(store, *existing));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kInMemory:
      return ConversationHistory::Create(store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd,
                                         spec.agent_role, spec.worktree_path);
  }
  return ConversationHistory::Create(store, spec.name, spec.session_id,
                                     spec.parent_session_id, spec.cwd,
                                     spec.agent_role, spec.worktree_path);
}

}  // namespace

void SessionCoordinator::Impl::PublishSessionReplaced(
    std::string reason, std::string forked_editor_text) {
  const std::string previous_cwd = broker.State().cwd;
  CancelActiveWorkspaceRestore();
  CancelAllApprovals(/*include_local=*/true);
  policy_gate.ResetSessionApprovals();
  baseline_workspace_tree.reset();
  prompt_sections_by_record_id.clear();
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
      .session_locator = std::string{history.session_locator()},
      .session_dir = (owned != nullptr && owned->store != nullptr)
                         ? std::string{owned->store->session_dir()}
                         : std::string{},
      .cwd = std::string{history.cwd()},
      .parent_session = std::string{history.parent_session()},
      .session_name = history.SessionName(),
      .provider = effective_provider,
      .model = effective_model,
      .thinking_level = effective_thinking,
      .persisted = owned != nullptr && owned->store != nullptr &&
                   owned->store->is_persisted(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = detail::ProjectLineage(history.LineageIds()),
      .records = detail::ProjectRecords(history),
      .labels = detail::ProjectLabels(history),
      .forked_editor_text = std::move(forked_editor_text),
  });
  // Resume/import/fork into a session recorded in another directory moves the
  // sandbox, user bash, policy gate, and tool pipeline to that directory.
  if (const std::string_view next_cwd = history.cwd();
      !next_cwd.empty() && next_cwd != previous_cwd) {
    SyncRuntimeWorkspace(next_cwd);
  }
  SyncActiveToolsFromHistory();
}

Result<void> SessionCoordinator::Impl::SubmitNewSession(
    const NewSession& command) {
  if (owned != nullptr && owned->store != nullptr) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                          ConversationHistory::Create(
                              *owned->store, command.name, command.session_id,
                              command.parent_session, history.cwd()));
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
  if (owned == nullptr || owned->store == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume persisted sessions on a detached history");
  }
  if (!owned->store->is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(*owned->store, command.session_path_or_id));
    owned->history = std::move(loaded);
    PublishSessionReplaced("resume");
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(command.session_path_or_id, history.cwd(),
                         owned->store->session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + command.session_path_or_id + "' does not exist");
  }
  if (resolved.kind == ResolvedSessionPath::Kind::kPath) {
    PIKE_ASSIGN_OR_RETURN(std::string imported,
                          owned->store->ImportJsonlFile(resolved.path));
    PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                          ConversationHistory::Load(*owned->store, imported));
    owned->history = std::move(loaded);
  } else {
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(*owned->store, resolved.path));
    owned->history = std::move(loaded);
  }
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

  const std::string previous_locator{history.session_locator().empty()
                                         ? history.session_id()
                                         : history.session_locator()};
  std::vector<std::pair<std::string, ConversationRecord>> branch_entries;
  if (!target_leaf_id.empty()) {
    for (const HistoryEntry* entry : history.BranchLineage(target_leaf_id)) {
      branch_entries.emplace_back(entry->id, entry->record);
    }
  }

  if (owned != nullptr && owned->store != nullptr &&
      owned->store->is_persisted()) {
    if (target_leaf_id.empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(*owned->store, {}, {}, previous_locator,
                                      history.cwd()));
      owned->history = std::move(next);
    } else {
      PIKE_ASSIGN_OR_RETURN(std::string forked_locator,
                            owned->store->CreateBranchedSession(
                                history.header(), previous_locator,
                                branch_entries, history.ResolvedLabels()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(*owned->store, forked_locator));
      owned->history = std::move(loaded);
    }
  } else {
    ConversationHistory next{detail::GenerateSessionId()};
    for (const auto& [_, rec] : branch_entries) {
      if (std::holds_alternative<LabelRecord>(rec)) {
        continue;
      }
      PIKE_TRY(next.Append(rec));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("fork", std::move(forked_editor_text));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCloneSession(
    const CloneSession& /*command*/) {
  const std::string previous_locator{history.session_locator().empty()
                                         ? history.session_id()
                                         : history.session_locator()};
  const std::string previous_cursor{history.active_cursor()};

  if (owned != nullptr && owned->store != nullptr &&
      owned->store->is_persisted()) {
    if (history.entries().empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(*owned->store, history.SessionName(), {},
                                      previous_locator, history.cwd()));
      owned->history = std::move(next);
    } else {
      std::vector<StoredRecord> all;
      all.reserve(history.entries().size());
      std::int64_t seq = 1;
      for (const HistoryEntry& entry : history.entries()) {
        all.push_back(StoredRecord{
            .id = entry.id,
            .parent_id = entry.parent_id,
            .seq = seq++,
            .timestamp = entry.timestamp,
            .created_at_ms = detail::ParseIsoTimestampMs(entry.timestamp)
                                 .value_or(detail::NowMs()),
            .record = entry.record,
        });
      }
      PIKE_ASSIGN_OR_RETURN(
          std::string cloned_locator,
          owned->store->CloneSession(history.header(), previous_locator, all,
                                     previous_cursor));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(*owned->store, cloned_locator));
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
  if (owned != nullptr && owned->store != nullptr) {
    PIKE_ASSIGN_OR_RETURN(std::string imported_locator,
                          owned->store->ImportJsonlFile(command.input_path));
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(*owned->store, imported_locator));
    owned->history = std::move(loaded);
  } else {
    PIKE_ASSIGN_OR_RETURN(
        SessionSnapshot snap,
        SqliteSessionStore::ParseJsonlFile(command.input_path, history.cwd()));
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
  const std::string_view export_cwd =
      !history.cwd().empty()
          ? history.cwd()
          : (owned != nullptr && owned->store != nullptr ? owned->store->cwd()
                                                         : std::string_view{});

  std::vector<StoredRecord> records;
  records.reserve(history.entries().size());
  std::int64_t seq = 1;
  for (const HistoryEntry& e : history.entries()) {
    records.push_back(StoredRecord{
        .id = e.id,
        .parent_id = e.parent_id,
        .seq = seq++,
        .timestamp = e.timestamp,
        .created_at_ms =
            detail::ParseIsoTimestampMs(e.timestamp).value_or(detail::NowMs()),
        .record = e.record,
    });
  }
  PIKE_ASSIGN_OR_RETURN(std::string written,
                        SqliteSessionStore::ExportToJsonlFile(
                            history.header(), records, history.active_cursor(),
                            export_cwd, command.output_path));
  Publish(SessionExported{.format = "jsonl", .output_path = written});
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

  auto owned = std::make_unique<Impl::Owned>();
  if (spec.mode == SessionOpenSpec::Mode::kInMemory) {
    owned->owned_store.emplace(SqliteSessionStore::InMemory(spec.cwd));
    owned->store = &*owned->owned_store;
    PIKE_ASSIGN_OR_RETURN(
        owned->history,
        ConversationHistory::Create(*owned->store, spec.name, spec.session_id,
                                    spec.parent_session_id, spec.cwd,
                                    spec.agent_role, spec.worktree_path));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string db_path,
                          ResolveSessionDatabasePath(spec.session_dir));
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                          SqliteSessionStore::Open(db_path, spec.cwd));
    owned->owned_store.emplace(std::move(store));
    owned->store = &*owned->owned_store;
    PIKE_ASSIGN_OR_RETURN(
        owned->history,
        OpenSessionHistory(*owned->store, spec, spec.session_dir));
  }

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::unique_ptr<SessionCoordinator>{
      new SessionCoordinator(std::move(impl))};
}

Result<std::unique_ptr<SessionCoordinator>>
SessionCoordinator::OpenWithSharedStore(pike::EventLoop& loop,
                                        pike::ai::ProviderAdapter& adapter,
                                        pike::tools::ToolPipeline& pipeline,
                                        SqliteSessionStore& shared_store,
                                        Config config, SessionOpenSpec spec) {
  if (!spec.session_id.empty() && !IsValidSessionId(spec.session_id)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Session id must be non-empty, contain only alphanumeric characters, "
        "'-', '_', and '.', and start and end with an alphanumeric character");
  }

  auto owned = std::make_unique<Impl::Owned>();
  owned->store = &shared_store;
  PIKE_ASSIGN_OR_RETURN(
      owned->history,
      OpenSessionHistory(shared_store, spec,
                         spec.session_dir.empty() ? shared_store.session_dir()
                                                  : spec.session_dir));
  if (!spec.parent_session_id.empty() || spec.agent_role != "root" ||
      !spec.worktree_path.empty()) {
    PIKE_TRY(owned->history.EnsurePersistedRow());
  }

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::unique_ptr<SessionCoordinator>{
      new SessionCoordinator(std::move(impl))};
}

void SessionCoordinator::PublishSubagentState(ActiveSubagent subagent) {
  impl_->Publish(SubagentStateChanged{.subagent = std::move(subagent)});
}

Result<void> SessionCoordinator::RecordSubagentCompletion(
    SubagentExecutionRecord record) {
  if (impl_->active_run != nullptr) {
    impl_->pending_subagent_records.push_back(std::move(record));
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(std::string id, impl_->CommitRecord(record));
  (void)id;
  return Ok();
}

}  // namespace pike::session
