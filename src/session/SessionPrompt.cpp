#include "SessionInternal.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

std::string_view StripDataUrlPrefix(std::string_view input) noexcept {
  if (!input.starts_with("data:")) {
    return input;
  }
  if (const std::size_t comma = input.find(',');
      comma != std::string_view::npos) {
    return input.substr(comma + 1U);
  }
  return input;
}

std::string BasenameOfPath(std::string_view path) {
  const std::filesystem::path p{path};
  std::string name = p.filename().string();
  return name.empty() ? std::string{path} : name;
}

struct LoadedAttachmentInput {
  std::string raw_bytes{};
  std::string filename{};
  std::string reference_label{};
};

Result<LoadedAttachmentInput> LoadAttachmentBytes(
    const pike::AttachmentInput& att, std::size_t idx,
    std::string_view session_cwd) {
  const bool has_path = att.path.has_value() && !att.path->empty();
  const bool has_data = att.data.has_value() && !att.data->empty();
  if (!has_path && !has_data) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachment[" + std::to_string(idx) +
                    "] requires non-empty 'path' or 'data'");
  }
  if (has_path && has_data) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachment[" + std::to_string(idx) +
                    "] cannot specify both 'path' and 'data'");
  }
  LoadedAttachmentInput out;
  out.filename = att.filename.value_or("");
  if (has_path) {
    std::string resolved_path = pike::config::ExpandTilde(*att.path);
    if (!resolved_path.empty() && resolved_path.front() != '/' &&
        !session_cwd.empty()) {
      if (auto res = pike::ResolvePathToCwd(resolved_path, session_cwd);
          res.has_value()) {
        resolved_path = std::move(*res);
      }
    }
    PIKE_ASSIGN_OR_RETURN(out.raw_bytes,
                          pike::ReadMediaFileBounded(
                              resolved_path, pike::kMaxPdfAttachmentBytes));
    if (out.filename.empty()) {
      out.filename = BasenameOfPath(resolved_path);
    }
    out.reference_label = std::move(resolved_path);
  } else {
    PIKE_ASSIGN_OR_RETURN(out.raw_bytes,
                          pike::Base64Decode(StripDataUrlPrefix(*att.data)));
    if (out.filename.empty()) {
      out.filename = "attachment-" + std::to_string(idx + 1U);
    }
    out.reference_label = out.filename;
  }
  return out;
}

Result<std::string> ExpandInvokedSkillsList(
    std::span<const std::string> requested,
    std::span<const std::string> disabled_skills,
    const std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::vector<std::string>& invoked_out) {
  std::string prefix;
  if (requested.empty()) {
    return prefix;
  }
  std::unordered_set<std::string_view> disabled_set(disabled_skills.begin(),
                                                    disabled_skills.end());
  std::unordered_set<std::string> seen_skills;
  seen_skills.reserve(requested.size());
  for (const std::string& raw_name : requested) {
    const std::string_view name = pike::TrimAscii(raw_name);
    if (name.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invoked_skills entries must be non-empty");
    }
    if (!seen_skills.emplace(name).second) {
      continue;
    }
    if (disabled_set.contains(name)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Skill '" + std::string{name} + "' is disabled in this session");
    }
    if (!current_resources) {
      return Fail(ErrorCode::kNotFound,
                  "Unknown skill '" + std::string{name} + "'");
    }
    const auto it = std::ranges::find(current_resources->skills, name,
                                      &pike::config::Skill::name);
    if (it == current_resources->skills.end()) {
      return Fail(ErrorCode::kNotFound,
                  "Unknown skill '" + std::string{name} + "'");
    }
    PIKE_ASSIGN_OR_RETURN(const std::string block,
                          pike::config::ExpandSkillBlock(*it));
    if (!prefix.empty()) {
      prefix += "\n\n";
    }
    prefix += block;
    invoked_out.emplace_back(name);
  }
  return prefix;
}

std::string ExpandTemplateIfApplicable(
    const std::string& prompt,
    const std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::optional<std::string>& template_name_out) {
  if (!current_resources || !prompt.starts_with('/')) {
    return prompt;
  }
  const std::size_t sp = prompt.find_first_of(" \t\r\n");
  const std::string_view cmd_name =
      sp == std::string_view::npos
          ? std::string_view{prompt}.substr(1U)
          : std::string_view{prompt}.substr(1U, sp - 1U);
  if (cmd_name.empty() ||
      pike::config::IsBuiltinHeadlessSlashCommand(cmd_name)) {
    return prompt;
  }
  const auto it =
      std::ranges::find(current_resources->prompt_templates, cmd_name,
                        &pike::config::PromptTemplate::name);
  if (it == current_resources->prompt_templates.end()) {
    return prompt;
  }
  template_name_out = std::string{cmd_name};
  return pike::config::ExpandPromptTemplate(
      prompt, current_resources->prompt_templates);
}

}  // namespace

Result<SessionCoordinator::Impl::PreparedPrompt>
SessionCoordinator::Impl::PreparePromptSubmission(const SubmitPrompt& command) {
  PreparedPrompt out;
  out.raw_text = command.prompt;

  PIKE_ASSIGN_OR_RETURN(
      std::string expanded_skills_prefix,
      ExpandInvokedSkillsList(command.invoked_skills, active_disabled_skills,
                              current_resources, out.invoked_skills));
  std::string body_text = ExpandTemplateIfApplicable(
      command.prompt, current_resources, out.template_name);

  std::string compiled_text;
  if (!expanded_skills_prefix.empty()) {
    compiled_text = std::move(expanded_skills_prefix);
    if (!body_text.empty()) {
      compiled_text += "\n\n";
      compiled_text += body_text;
    }
  } else {
    compiled_text = std::move(body_text);
  }

  if (compiled_text != command.prompt) {
    out.expanded_text = std::move(compiled_text);
  }
  return out;
}

Result<SessionCoordinator::Impl::PreparedPrompt>
SessionCoordinator::Impl::PrepareAttachments(
    PreparedPrompt out, std::span<const AttachmentInput> attachments,
    std::string_view cwd, const std::optional<pike::ai::ModelInfo>& model_info,
    CancelToken token) {
  std::string compiled_text =
      out.expanded_text.empty() ? out.raw_text : std::move(out.expanded_text);
  if (attachments.size() > pike::kMaxAttachmentsPerTurn) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachments exceed limit of " +
                    std::to_string(pike::kMaxAttachmentsPerTurn) + " per turn");
  }

  const bool known_modalities =
      model_info.has_value() && model_info->input_modalities_provenance !=
                                    pike::ai::MetadataProvenance::kUnknown;
  const bool has_text =
      pike::HasNonWhitespace(out.raw_text) || !out.invoked_skills.empty();

  std::unordered_set<std::string> seen_sha256;
  seen_sha256.reserve(attachments.size());
  std::size_t total_image_bytes = 0U;

  for (std::size_t i = 0; i < attachments.size(); ++i) {
    if (token.IsCancelled())
      return Fail(ErrorCode::kCancelled, "prompt cancelled");
    PIKE_ASSIGN_OR_RETURN(LoadedAttachmentInput loaded,
                          LoadAttachmentBytes(attachments[i], i, cwd));
    if (token.IsCancelled())
      return Fail(ErrorCode::kCancelled, "prompt cancelled");
    const std::span<const std::uint8_t> byte_span{
        reinterpret_cast<const std::uint8_t*>(loaded.raw_bytes.data()),
        loaded.raw_bytes.size()};
    PIKE_ASSIGN_OR_RETURN(const pike::ValidatedMedia validated,
                          pike::ValidateMediaBytes(byte_span));

    if (!seen_sha256.insert(validated.sha256).second) {
      continue;
    }

    const bool is_pdf = (validated.mime_type == "application/pdf");
    if (!is_pdf) {
      if (total_image_bytes + loaded.raw_bytes.size() >
          pike::kMaxTotalImageBytesPerTurn) {
        return Fail(ErrorCode::kInvalidArgument,
                    "total image attachments exceed 80 MiB per-turn limit");
      }
      total_image_bytes += loaded.raw_bytes.size();
    }

    if (known_modalities) {
      const bool supported = is_pdf ? model_info->SupportsDocumentInput()
                                    : model_info->SupportsImageInput();
      if (!supported) {
        if (!has_text) {
          return Fail(ErrorCode::kInvalidArgument,
                      "Model '" + model_info->id + "' does not support " +
                          std::string{is_pdf ? "PDF document" : "image"} +
                          " input");
        }
        if (!compiled_text.empty() && !compiled_text.ends_with('\n')) {
          compiled_text.push_back('\n');
        }
        compiled_text +=
            std::string{is_pdf ? "[PDF attachment: " : "[Image attachment: "} +
            loaded.reference_label + "]";
        out.media_diagnostics.push_back(pike::config::ResourceDiagnostic{
            .severity = pike::config::DiagnosticSeverity::kWarning,
            .scope = "media",
            .path = loaded.reference_label,
            .message = "Active model '" + model_info->id +
                       "' does not support " +
                       std::string{is_pdf ? "document" : "image"} +
                       " input; stripped inline attachment '" +
                       loaded.filename + "' and retained path reference",
        });
        continue;
      }
    }

    PIKE_ASSIGN_OR_RETURN(
        pike::MediaRef ref,
        out.staged_media.Store(byte_span, std::move(loaded.filename)));
    out.attachments.push_back(std::move(ref));
  }

  if (compiled_text != out.raw_text) {
    out.expanded_text = std::move(compiled_text);
  }
  return out;
}

namespace {

std::optional<std::string> ParseSlashCommandArgs(std::string_view raw,
                                                 std::string_view prefix) {
  auto is_ws = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
  };
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  while (!raw.empty() && is_ws(raw.back())) raw.remove_suffix(1);
  if (!raw.starts_with(prefix)) return std::nullopt;
  if (raw.size() == prefix.size()) return std::string{};
  if (!is_ws(raw[prefix.size()])) return std::nullopt;
  raw.remove_prefix(prefix.size());
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  return std::string{raw};
}

std::optional<ProjectTrustAction> ParseHeadlessTrustAction(
    std::string_view raw) {
  if (raw.empty() || raw == "approve" || raw == "trust") {
    return ProjectTrustAction::kTrust;
  }
  if (raw == "parent") return ProjectTrustAction::kTrustParent;
  if (raw == "session") return ProjectTrustAction::kTrustSessionOnly;
  if (raw == "deny" || raw == "untrust") return ProjectTrustAction::kUntrust;
  if (raw == "deny_session" || raw == "untrust_session") {
    return ProjectTrustAction::kUntrustSessionOnly;
  }
  if (raw == "clear") return ProjectTrustAction::kClear;
  return std::nullopt;
}

}  // namespace

void SessionCoordinator::Impl::PublishQueue(std::vector<QueuedPrompt> prompts) {
  Publish(QueuedPromptsChanged{.prompts = std::move(prompts)});
}

Result<void> SessionCoordinator::Impl::EnqueuePrompt(PreparedPrompt prepared,
                                                     PromptDelivery delivery) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  auto queued = broker.State().queued_prompts;
  const std::string effective_text = !prepared.expanded_text.empty()
                                         ? prepared.expanded_text
                                         : prepared.raw_text;
  queued.push_back({.id = next_queued_prompt_id++,
                    .delivery = delivery,
                    .text = effective_text,
                    .raw_text = std::move(prepared.raw_text),
                    .invoked_skills = std::move(prepared.invoked_skills),
                    .template_name = std::move(prepared.template_name),
                    .attachments = std::move(prepared.attachments)});
  prompt_queue_held = false;
  PublishQueue(std::move(queued));
  return Ok();
}

std::vector<QueuedPrompt> SessionCoordinator::Impl::TakeQueuedPrompts(
    PromptDelivery delivery) {
  const auto mode = delivery == PromptDelivery::kSteer
                        ? settings.Effective().steering_mode
                        : settings.Effective().follow_up_mode;
  std::vector<QueuedPrompt> taken, remaining;
  remaining.reserve(broker.State().queued_prompts.size());
  for (const QueuedPrompt& item : broker.State().queued_prompts) {
    if (item.delivery == delivery &&
        (mode == pike::config::QueueDeliveryMode::kAll || taken.empty())) {
      taken.push_back(item);
    } else {
      remaining.push_back(item);
    }
  }
  if (!taken.empty()) {
    PublishQueue(std::move(remaining));
  }
  return taken;
}

Result<void> SessionCoordinator::Impl::AdmitOrEnqueuePrompt(
    PreparedPrompt prepared, PromptDelivery delivery) {
  media.Adopt(std::move(prepared.staged_media));
  const auto weak = lifetime.Weak();
  if (!prepared.media_diagnostics.empty()) {
    PublishMediaDiagnostics(prepared.media_diagnostics);
    if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
      return Ok();
    }
  }
  if (HasActiveWork()) {
    return EnqueuePrompt(std::move(prepared), delivery);
  }
  const std::string turn_id = detail::GenerateSessionId();
  prompt_queue_held = false;
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = prepared.raw_text, .turn_id = turn_id});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return Ok();
  }
  StartPromptRun(turn_id,
                 UserPromptRecord{
                     .text = std::move(prepared.raw_text),
                     .expanded_text = std::move(prepared.expanded_text),
                     .invoked_skills = std::move(prepared.invoked_skills),
                     .template_name = std::move(prepared.template_name),
                     .attachments = std::move(prepared.attachments),
                     .timestamp_ms = detail::NowMs(),
                 });
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitPromptRun(
    const SubmitPrompt& command) {
  if (command.reject_if_busy &&
      (HasActiveWork() || !broker.State().queued_prompts.empty())) {
    return Fail(ErrorCode::kBusy, "Prompt already in progress");
  }
  if (!command.literal_text && command.attachments.empty() &&
      command.invoked_skills.empty()) {
    if (auto compact_instructions =
            ParseSlashCommandArgs(command.prompt, "/compact");
        compact_instructions.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /compact while a run is active");
      }
      return SubmitCompact(
          CompactSession{.instructions = std::move(*compact_instructions)});
    }
    if (auto reload_args = ParseSlashCommandArgs(command.prompt, "/reload");
        reload_args.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /reload while a run is active");
      }
      return SubmitReloadResources(ReloadResources{});
    }
    if (auto trust_args = ParseSlashCommandArgs(command.prompt, "/trust");
        trust_args.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /trust while a run is active");
      }
      const auto action = ParseHeadlessTrustAction(*trust_args);
      if (!action.has_value()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "invalid /trust action '" + *trust_args +
                        "' (expected approve|parent|session|deny|deny_session|"
                        "clear)");
      }
      return SubmitSetProjectTrust(SetProjectTrust{.action = *action});
    }
  }
  PIKE_ASSIGN_OR_RETURN(PreparedPrompt prepared,
                        PreparePromptSubmission(command));
  if (!command.attachments.empty()) {
    prepared.staged_media = media.ForSubmission();
    PIKE_ASSIGN_OR_RETURN(
        prepared,
        PrepareAttachments(
            std::move(prepared), command.attachments, broker.State().cwd,
            models.Catalog().ResolveModel(settings.Effective().model), {}));
  }
  return AdmitOrEnqueuePrompt(std::move(prepared), command.delivery);
}

void SessionCoordinator::Impl::SubmitPromptAsync(
    SubmitPrompt command, std::move_only_function<void(Status)> complete,
    std::move_only_function<void()> before_admission) {
  if (broker.State().status == SessionStatus::kClosed) {
    complete(Fail(ErrorCode::kInvalidArgument, "session is closed"));
    return;
  }
  if (command.reject_if_busy && (HasPendingSubmission() || HasActiveWork() ||
                                 !broker.State().queued_prompts.empty())) {
    complete(Fail(ErrorCode::kBusy, "Prompt already in progress"));
    return;
  }
  if (!HasPendingSubmission() && !draining_submissions &&
      (command.attachments.empty() || !config.offload_pool)) {
    complete(SubmitPromptRun(command));
    return;
  }
  // A pending head can start the next run while idle. Every other pending
  // submission needs a queue slot, even before its files have been opened.
  const auto outstanding =
      submissions.size() + broker.State().queued_prompts.size();
  if ((HasActiveWork() && outstanding >= config.max_queued_prompts) ||
      outstanding > config.max_queued_prompts) {
    complete(Fail(ErrorCode::kInvalidArgument, "prompt queue is full"));
    return;
  }
  submissions.push_back(
      {std::move(command), std::move(complete), std::move(before_admission)});
  DrainSubmissions();
}

void SessionCoordinator::Impl::DrainSubmissions() {
  if (draining_submissions || attachment_load.Active()) return;
  const auto weak = lifetime.Weak();
  draining_submissions = true;
  while (!submissions.empty()) {
    auto& command = submissions.front().command;
    if (command.attachments.empty() || !config.offload_pool) {
      auto next = std::move(submissions.front());
      submissions.pop_front();
      if (next.before_admission) next.before_admission();
      if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
        next.complete(Fail(ErrorCode::kCancelled, "session closed"));
        if (!weak.Alive()) return;
        continue;
      }
      next.complete(SubmitPromptRun(next.command));
      if (!weak.Alive()) return;
      continue;
    }
    auto prepared = PreparePromptSubmission(command);
    if (!prepared) {
      FinishSubmission(std::move(prepared));
      if (!weak.Alive()) return;
      continue;
    }
    prepared->staged_media = media.ForSubmission();
    auto& pool = *config.offload_pool;
    auto load = [prepared = std::move(*prepared),
                 inputs = std::move(command.attachments),
                 cwd = broker.State().cwd,
                 model = models.Catalog().ResolveModel(
                     settings.Effective().model)](CancelToken token) mutable {
      return PrepareAttachments(std::move(prepared), inputs, cwd, model, token);
    };
    attachment_load.Start(
        loop,
        [&pool, load = std::move(load)](CancelToken token) mutable {
          return pool.RunOwned(
              [load = std::move(load), token]() mutable { return load(token); },
              token);
        },
        [weak](Result<PreparedPrompt> result) {
          if (auto* self = weak.Get())
            self->FinishSubmission(std::move(result));
        });
    if (!weak.Alive()) return;
    if (attachment_load.Active()) break;
  }
  draining_submissions = false;
}

void SessionCoordinator::Impl::FinishSubmission(
    Result<PreparedPrompt> prepared) {
  const auto weak = lifetime.Weak();
  const bool was_draining = std::exchange(draining_submissions, true);
  auto next = std::move(submissions.front());
  submissions.pop_front();
  if (prepared && next.before_admission) next.before_admission();
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    next.complete(Fail(ErrorCode::kCancelled, "session closed"));
  } else {
    Status result = prepared ? AdmitOrEnqueuePrompt(std::move(*prepared),
                                                    next.command.delivery)
                             : Status{std::unexpected(prepared.error())};
    next.complete(std::move(result));
  }
  if (!weak.Alive()) return;
  draining_submissions = was_draining;
  DrainSubmissions();
}

void SessionCoordinator::Impl::CancelSubmissions() {
  auto pending = std::exchange(submissions, {});
  attachment_load.Cancel();
  for (auto& item : pending) {
    item.complete(
        Fail(ErrorCode::kCancelled, "prompt cancelled before admission"));
  }
}

}  // namespace pike::session
