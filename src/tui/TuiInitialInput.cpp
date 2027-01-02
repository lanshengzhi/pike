#include "TuiController.hpp"

#include "pike/frontend/PromptInput.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/OffloadPool.hpp"

#include <algorithm>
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
        std::ranges::any_of(initial_positionals_, [](const auto& arg) {
          return arg.starts_with('@');
        });
    if (!needs_io) {
      auto input = pike::frontend::BuildPromptInput(
          std::exchange(initial_positionals_, {}), {}, {});
      if (!input) {
        SetPersistentStatus(ResultMessage(input.error()));
        return Render();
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
            } else {
              for (auto& msg : input->messages)
                self->pending_initial_messages_.push_back(std::move(msg));
              self->inline_media_blobs_.merge(input->blobs);
              self->pending_attachments_ = std::move(input->attachments);
              self->pending_image_meta_ = std::move(input->metadata);
              if (input->blocked_images)
                self->SetPersistentStatus(
                    "initial images blocked by settings "
                    "(tui.images.block_images=true)");
              self->DispatchNextInitialMessage();
              if (!weak.Alive()) return;
            }
            self->SyncActivity();
            self->Render();
          });
      if (!weak.Alive()) return;
      SyncActivity();
      return Render();
    }
  }
  if (pending_initial_messages_.empty()) return;
  std::string msg = std::move(pending_initial_messages_.front());
  pending_initial_messages_.pop_front();
  SubmitPromptLine(msg, pike::session::PromptDelivery::kSteer);
}

}  // namespace pike::tui::detail
