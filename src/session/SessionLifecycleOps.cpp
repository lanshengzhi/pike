#include "SessionCoordinatorImpl.hpp"

#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "JsonlSessionStore.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

Result<ConversationHistory> FinishOpenedHistory(ConversationHistory history,
                                                const SessionOpenSpec& spec) {
  if (!spec.fork_record_id.empty()) {
    PIKE_TRY(history.Fork(spec.fork_record_id));
  }
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

}  // namespace

Result<ConversationHistory> SessionCoordinator::Impl::Owned::LoadHistory(
    std::string_view session_id_or_path,
    std::unique_ptr<JsonlSessionStore>* previous_external_out) {
  if (session_id_or_path.ends_with(".jsonl") ||
      session_id_or_path.find('/') != std::string_view::npos ||
      session_id_or_path.find('\\') != std::string_view::npos) {
    const std::string norm =
        detail::NormalizePath(session_id_or_path, store->cwd());
    const std::string parent_dir =
        std::filesystem::path{norm}.parent_path().string();
    if (!parent_dir.empty() && store->is_persisted() &&
        !detail::PathsEqual(parent_dir, store->session_dir())) {
      // Load against a staged store first so a failed resume leaves the
      // existing `external_store` and active history intact (fail closed).
      PIKE_ASSIGN_OR_RETURN(JsonlSessionStore opened,
                            JsonlSessionStore::Open(parent_dir, store->cwd()));
      auto staged = std::make_unique<JsonlSessionStore>(std::move(opened));
      PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                            ConversationHistory::Load(*staged, norm));
      if (previous_external_out != nullptr) {
        *previous_external_out = std::move(external_store);
      }
      external_store = std::move(staged);
      store = external_store.get();
      return loaded;
    }
    return ConversationHistory::Load(*store, norm);
  }
  return ConversationHistory::Load(*store, session_id_or_path);
}

Result<ConversationHistory>
SessionCoordinator::Impl::Owned::OpenExistingHistory(
    const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (spec.session_arg.ends_with(".jsonl")) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                          LoadHistory(spec.session_arg));
    return FinishOpenedHistory(std::move(opened_history), spec);
  }
  if (!store->is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                          ConversationHistory::Load(*store, spec.session_arg));
    return FinishOpenedHistory(std::move(opened_history), spec);
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, spec.session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{spec.session_arg} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                        LoadHistory(resolved.path));
  return FinishOpenedHistory(std::move(opened_history), spec);
}

Result<ConversationHistory> SessionCoordinator::Impl::Owned::OpenHistory(
    const SessionOpenSpec& spec, std::string_view session_dir_arg) {
  switch (spec.mode) {
    case SessionOpenSpec::Mode::kNew:
    case SessionOpenSpec::Mode::kInMemory:
      return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd);
    case SessionOpenSpec::Mode::kContinue: {
      PIKE_ASSIGN_OR_RETURN(auto most_recent,
                            FindMostRecentSession(spec.cwd, session_dir_arg));
      if (!most_recent.has_value()) {
        return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                           spec.parent_session_id, spec.cwd);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                            LoadHistory(*most_recent));
      if (!spec.name.empty()) {
        PIKE_TRY(opened_history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return opened_history;
    }
    case SessionOpenSpec::Mode::kOpen:
      return OpenExistingHistory(spec);
    case SessionOpenSpec::Mode::kFork: {
      if (spec.session_arg.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--fork requires a session path or id");
      }
      if (!spec.session_id.empty()) {
        PIKE_ASSIGN_OR_RETURN(
            auto existing,
            FindSessionByExactId(spec.session_id, spec.cwd, session_dir_arg));
        if (existing.has_value()) {
          return Fail(
              ErrorCode::kAlreadyExists,
              "session already exists with id '" + spec.session_id + "'");
        }
      }
      PIKE_ASSIGN_OR_RETURN(
          ResolvedSessionPath resolved,
          ResolveSessionPath(spec.session_arg, spec.cwd, session_dir_arg));
      if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
        return Fail(ErrorCode::kNotFound, "no session found matching '" +
                                              std::string{spec.session_arg} +
                                              "'");
      }
      PIKE_ASSIGN_OR_RETURN(
          std::string forked_path,
          store->ForkSession(resolved.path, spec.cwd, spec.session_id));
      PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                            ConversationHistory::Load(*store, forked_path));
      if (!spec.name.empty()) {
        PIKE_TRY(opened_history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return opened_history;
    }
    case SessionOpenSpec::Mode::kSessionId: {
      if (spec.session_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--session-id requires a valid session id");
      }
      PIKE_ASSIGN_OR_RETURN(
          auto existing,
          FindSessionByExactId(spec.session_id, spec.cwd, session_dir_arg));
      if (existing.has_value()) {
        PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                              LoadHistory(*existing));
        if (!spec.name.empty()) {
          PIKE_TRY(opened_history.Append(SessionInfoRecord{.name = spec.name}));
        }
        return opened_history;
      }
      // --session-id names one exact session: a prefix match on another
      // session must never be hijacked, so only an exact id resumes.
      if (auto exact_file = store->FindFileForSessionId(spec.session_id);
          exact_file.has_value()) {
        PIKE_ASSIGN_OR_RETURN(ConversationHistory opened_history,
                              ConversationHistory::Load(*store, *exact_file));
        if (!spec.name.empty()) {
          PIKE_TRY(opened_history.Append(SessionInfoRecord{.name = spec.name}));
        }
        return opened_history;
      }
      return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd);
    }
  }
  return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                     spec.parent_session_id, spec.cwd);
}

void SessionCoordinator::Impl::PublishSessionReplaced(
    std::string reason, std::string forked_editor_text) {
  const std::string previous_cwd = broker.State().cwd;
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
  // user bash working directory and tool pipeline to that directory.
  if (const std::string_view next_cwd = history.cwd();
      next_cwd != previous_cwd) {
    SyncRuntimeWorkspace(next_cwd);
  }
  SyncActiveToolsFromHistory();
}

Result<void> SessionCoordinator::Impl::SubmitNewSession(
    const NewSession& command) {
  const auto weak = lifetime.Weak();
  if (owned != nullptr && owned->store != nullptr) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                          ConversationHistory::Create(
                              *owned->store, command.name, command.session_id,
                              command.parent_session, history.cwd()));
    TerminateBackgroundJobsForLeave("new_session", /*publish_patches=*/true);
    if (!weak.Alive()) {
      return Ok();
    }
    owned->history = std::move(next);
  } else {
    TerminateBackgroundJobsForLeave("new_session", /*publish_patches=*/true);
    if (!weak.Alive()) {
      return Ok();
    }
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
  const auto weak = lifetime.Weak();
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
    TerminateBackgroundJobsForLeave("resume_session", /*publish_patches=*/true);
    if (!weak.Alive()) {
      return Ok();
    }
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
  std::unique_ptr<JsonlSessionStore> previous_external;
  PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                        owned->LoadHistory(resolved.path, &previous_external));
  TerminateBackgroundJobsForLeave("resume_session", /*publish_patches=*/true);
  if (!weak.Alive()) {
    return Ok();
  }
  owned->history = std::move(loaded);
  PublishSessionReplaced("resume");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitForkSession(
    const ForkSession& command) {
  const auto weak = lifetime.Weak();
  std::string target_leaf_id;
  std::string forked_editor_text;
  if (!command.entry_id.empty()) {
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

  TerminateBackgroundJobsForLeave("fork_session", /*publish_patches=*/true);
  if (!weak.Alive()) {
    return Ok();
  }
  if (command.entry_id.empty()) {
    target_leaf_id = std::string{history.active_cursor()};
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
      PIKE_ASSIGN_OR_RETURN(std::string forked_path,
                            owned->store->CreateBranchedSession(
                                history.header(), previous_locator,
                                branch_entries, history.ResolvedLabels()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(*owned->store, forked_path));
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
  const auto weak = lifetime.Weak();
  TerminateBackgroundJobsForLeave("clone_session", /*publish_patches=*/true);
  if (!weak.Alive()) {
    return Ok();
  }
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
          std::string cloned_path,
          owned->store->CloneSession(history.header(), previous_locator, all,
                                     previous_cursor));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(*owned->store, cloned_path));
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
  const auto weak = lifetime.Weak();
  if (command.input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "import path must not be empty");
  }
  if (owned != nullptr && owned->store != nullptr) {
    PIKE_ASSIGN_OR_RETURN(std::string imported_path,
                          owned->store->ImportJsonlFile(command.input_path));
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(*owned->store, imported_path));
    TerminateBackgroundJobsForLeave("import_session", /*publish_patches=*/true);
    if (!weak.Alive()) {
      return Ok();
    }
    owned->history = std::move(loaded);
  } else {
    PIKE_ASSIGN_OR_RETURN(
        SessionSnapshot snap,
        JsonlSessionStore::ParseJsonlFile(command.input_path, history.cwd()));
    ConversationHistory next{snap.header.id};
    for (StoredRecord& rec : snap.records) {
      PIKE_TRY(next.Append(std::move(rec.record)));
    }
    TerminateBackgroundJobsForLeave("import_session", /*publish_patches=*/true);
    if (!weak.Alive()) {
      return Ok();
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
                        JsonlSessionStore::ExportToJsonlFile(
                            history.header(), records, export_cwd,
                            command.output_path, history.session_locator()));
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
    owned->owned_store.emplace(JsonlSessionStore::InMemory(spec.cwd));
    owned->store = &*owned->owned_store;
    PIKE_ASSIGN_OR_RETURN(
        owned->history,
        ConversationHistory::Create(*owned->store, spec.name, spec.session_id,
                                    spec.parent_session_id, spec.cwd));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string session_dir,
                          ResolveSessionDir(spec.session_dir, spec.cwd));
    PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                          JsonlSessionStore::Open(session_dir, spec.cwd));
    owned->owned_store.emplace(std::move(store));
    owned->store = &*owned->owned_store;
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          owned->OpenHistory(spec, spec.session_dir));
  }

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::make_unique<SessionCoordinator>(PassKey{}, std::move(impl));
}

}  // namespace pike::session
