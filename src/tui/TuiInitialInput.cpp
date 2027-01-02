#include "TuiController.hpp"

#include "TextLayout.hpp"

#include "pike/frontend/PromptInput.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/OffloadPool.hpp"

#include <iterator>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pike::tui::detail {

pike::Result<TuiController::InitialInput> TuiController::PrepareInitialInput(
    std::vector<std::string> positionals,
    std::vector<pike::AttachmentInput> atts, bool block_images,
    pike::CancelToken token) {
  InitialInput out;
  if (!positionals.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        auto input, pike::frontend::BuildPromptInput(positionals, {}, token));
    out.messages = std::move(input.prompts);
    atts = std::move(input.initial_attachments);
  }
  for (auto& att : atts) {
    if (token.IsCancelled())
      return pike::Fail(pike::ErrorCode::kCancelled, "initial input cancelled");
    const std::string mime = att.mime_type.value_or("");
    const bool is_pdf = (mime == "application/pdf");
    if (!is_pdf && block_images) {
      out.blocked_images = true;
      continue;
    }
    PendingImageMeta meta{};
    if (!is_pdf) {
      std::optional<std::string> raw;
      if (att.data.has_value() && !att.data->empty()) {
        if (auto dec = pike::Base64Decode(*att.data)) {
          raw = std::move(*dec);
        }
      } else if (att.path.has_value() && !att.path->empty()) {
        if (auto bytes = pike::ReadMediaFileBounded(
                *att.path, pike::kMaxImageAttachmentBytes)) {
          raw = std::move(*bytes);
        }
      }
      if (raw) {
        meta.byte_size = raw->size();
        const std::span<const std::uint8_t> bytes{
            reinterpret_cast<const std::uint8_t*>(raw->data()), raw->size()};
        if (auto validated = pike::ValidateMediaBytes(bytes);
            validated.has_value()) {
          out.blobs.try_emplace(validated->sha256, *raw);
        }
        const std::string eff_mime =
            !mime.empty()
                ? mime
                : pike::DetectSupportedImageMimeType(bytes).value_or("");
        if (const auto dims = pike::ParseImageDimensions(bytes, eff_mime)) {
          meta.width = dims->width;
          meta.height = dims->height;
        }
      }
    }
    out.attachments.push_back(std::move(att));
    out.metadata.push_back(meta);
  }
  return out;
}

void TuiController::DispatchNextInitialMessage() {
  if (!initial_positionals_.empty() || !pending_initial_attachments_.empty()) {
    const bool needs_io =
        !pending_initial_attachments_.empty() ||
        pike::frontend::HasFileArguments(initial_positionals_);
    if (!needs_io) {
      auto input = pike::frontend::BuildPromptInput(
          std::exchange(initial_positionals_, {}), {}, {});
      if (!input) {
        SetPersistentStatus(ResultMessage(input.error()));
        Render();
        return RequestExit(2);
      }
      for (auto& msg : input->prompts)
        pending_initial_messages_.push_back(std::move(msg));
    } else {
      auto& pool = channel_.Offload();
      const auto weak = lifetime_.Weak();
      auto load = [args = std::exchange(initial_positionals_, {}),
                   atts = std::exchange(pending_initial_attachments_, {}),
                   block_images = EffectiveSettings().tui.images.block_images](
                      pike::CancelToken token) mutable {
        return PrepareInitialInput(std::move(args), std::move(atts),
                                   block_images, token);
      };
      initial_input_.Start(
          channel_.Loop(),
          [&pool, load = std::move(load)](pike::CancelToken token) mutable {
            return pool.RunOwned([load = std::move(load),
                                  token]() mutable { return load(token); },
                                 token);
          },
          [weak](pike::Result<InitialInput> input) {
            auto* self = weak.Get();
            if (!self || self->exit_requested_) return;
            if (!input) {
              self->pending_initial_messages_.clear();
              self->SetPersistentStatus(ResultMessage(input.error()));
              self->Render();
              return self->RequestExit(2);
            }
            for (auto& msg : input->messages)
              self->pending_initial_messages_.push_back(std::move(msg));
            self->inline_media_blobs_.merge(input->blobs);
            if (input->blocked_images)
              self->SetPersistentStatus(
                  "initial images blocked by settings "
                  "(tui.images.block_images=true)");
            self->SubmitInitialMessage(std::move(*input));
            if (!weak.Alive()) return;
            self->SyncActivity();
            self->Render();
          });
      if (!weak.Alive()) return;
      SyncActivity();
      return Render();
    }
  }
  SubmitInitialMessage({});
}

void TuiController::SubmitInitialMessage(InitialInput input) {
  if (pending_initial_messages_.empty()) {
    pending_attachments_.insert(
        pending_attachments_.begin(),
        std::make_move_iterator(input.attachments.begin()),
        std::make_move_iterator(input.attachments.end()));
    pending_image_meta_.insert(pending_image_meta_.begin(),
                               input.metadata.begin(), input.metadata.end());
    return;
  }
  std::string msg = std::move(pending_initial_messages_.front());
  pending_initial_messages_.pop_front();
  SubmitPromptLine(msg, pike::session::PromptDelivery::kSteer,
                   std::move(input));
}

void TuiController::RestoreQueuedPromptsToEditor(bool quiet_if_empty) {
  if (base_.queued_prompts.empty() && !channel_.HasPendingSubmission()) {
    if (!quiet_if_empty) {
      SetTransientStatus("no queued prompts to restore");
      Render();
    }
    return;
  }
  std::vector<std::string> parts;
  parts.reserve(base_.queued_prompts.size() + 1U);
  for (const auto d : {pike::session::PromptDelivery::kSteer,
                       pike::session::PromptDelivery::kFollowUp}) {
    for (const auto& qp : base_.queued_prompts) {
      if (qp.delivery == d) parts.push_back(qp.text);
    }
  }
  // Clearing synchronously settles the outstanding submissions. Collect the
  // original drafts in callback order before restoring the current editor.
  restoring_prompts_.emplace();
  const bool cleared = SubmitCmd(pike::session::ClearQueuedPrompts{});
  auto restored = std::exchange(restoring_prompts_, std::nullopt);
  if (!cleared || !restored) {
    if (!quiet_if_empty) Render();
    return;
  }
  parts.insert(parts.end(), restored->messages.begin(),
               restored->messages.end());
  pending_attachments_.insert(
      pending_attachments_.begin(),
      std::make_move_iterator(restored->attachments.begin()),
      std::make_move_iterator(restored->attachments.end()));
  pending_image_meta_.insert(pending_image_meta_.begin(),
                             restored->metadata.begin(),
                             restored->metadata.end());
  if (const std::string cur = editor_.ExpandedText(); !TrimAscii(cur).empty()) {
    parts.push_back(cur);
  }
  editor_.SetText(JoinStrings(parts, "\n\n"), kEditorEnd);
  ResetHistoryCursor(history_cursor_, history_);
  if (!quiet_if_empty) {
    SetTransientStatus("restored queued prompts to editor");
    Render();
  }
}

void TuiController::DequeuePromptsToEditor() {
  RestoreQueuedPromptsToEditor(/*quiet_if_empty=*/false);
}

}  // namespace pike::tui::detail
