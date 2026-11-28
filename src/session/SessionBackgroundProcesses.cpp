#include "SessionCoordinatorImpl.hpp"

#include "GeneratedId.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

std::vector<ReadBackgroundProcess> ProjectBackgroundProcesses(
    const std::vector<pike::tools::BackgroundProcessInfo>& list) {
  std::vector<ReadBackgroundProcess> out;
  out.reserve(list.size());
  for (const pike::tools::BackgroundProcessInfo& item : list) {
    out.push_back(ReadBackgroundProcess{
        .session_id = item.session_id,
        .command = item.command,
        .workdir = item.workdir,
        .tty = item.tty,
        .running = item.running,
        .exit_code = item.exit_code,
    });
  }
  return out;
}

std::string FormatBackgroundCompletionMessage(
    const pike::tools::BackgroundProcessCompletion& completed) {
  std::string msg = "<background_process_completed session_id=\"" +
                    completed.session_id + "\" exit_code=\"" +
                    std::to_string(completed.exit_code) +
                    "\">\nCommand: " + completed.command;
  if (!completed.output_tail.empty()) {
    msg += "\nOutput:\n";
    msg += completed.output_tail;
  }
  msg += "\n</background_process_completed>";
  return msg;
}

}  // namespace

void SessionCoordinator::Impl::AttachBackgroundProcessObserver() {
  const auto weak = lifetime.Weak();
  pipeline.SetBackgroundProcessObserver(
      [weak](const std::vector<pike::tools::BackgroundProcessInfo>& active_list,
             const std::optional<pike::tools::BackgroundProcessCompletion>&
                 completed) {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->Publish(BackgroundProcessesUpdated{
            .processes = ProjectBackgroundProcesses(active_list),
        });
        if (!completed.has_value()) {
          return;
        }
        std::string msg = FormatBackgroundCompletionMessage(*completed);
        if (self->broker.State().status == SessionStatus::kRunning) {
          self->EnqueueBackgroundNotification(std::move(msg));
        } else if (self->broker.State().status == SessionStatus::kIdle) {
          (void)self->CommitRecord(ConversationRecord{RuntimeContextDeltaRecord{
              .kind = "background_process_completed",
              .content = std::move(msg),
              .timestamp_ms = detail::NowMs(),
          }});
        }
      });
}

void SessionCoordinator::Impl::EnqueueBackgroundNotification(
    std::string message) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return;
  }
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  queued.push_back(QueuedPrompt{
      .id = next_queued_prompt_id++,
      .delivery = PromptDelivery::kFollowUp,
      .text = message,
      .raw_text = std::move(message),
  });
  PublishQueue(std::move(queued));
}

}  // namespace pike::session
