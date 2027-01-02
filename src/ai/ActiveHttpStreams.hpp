#pragma once

#include "AiInternal.hpp"
#include "GatewayErrors.hpp"
#include "StreamLiveness.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace pike::ai::proto_detail {

class ActiveHttpStreams {
 public:
  explicit ActiveHttpStreams(pike::HttpClient& http) noexcept : http_(http) {}
  ~ActiveHttpStreams() {
    lifetime_.Invalidate();
    const std::vector<pike::OpId> ops(active_ops_.begin(), active_ops_.end());
    active_ops_.clear();
    for (const auto op : ops) (void)http_.Cancel(op);
  }
  ActiveHttpStreams(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams& operator=(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams(ActiveHttpStreams&&) = delete;
  ActiveHttpStreams& operator=(ActiveHttpStreams&&) = delete;

  using FeedEventFn =
      std::move_only_function<pike::Status(const pike::SseParser::Event&)>;
  using FinalizeFn = std::move_only_function<pike::Status()>;

  [[nodiscard]] pike::Result<pike::OpId> StartSseStream(
      pike::HttpRequest request, GatewayStage stage, FeedEventFn feed_sse_event,
      FinalizeFn on_eof, detail::StreamCompletionCallback on_complete,
      std::size_t max_sse_buffer_bytes,
      detail::StreamLiveness::Config liveness_cfg,
      detail::TerminalSignal& terminal_signal);

  bool Cancel(pike::OpId op) noexcept {
    return active_ops_.erase(op) > 0 && http_.Cancel(op);
  }

 private:
  struct Ctx;

  static std::unique_ptr<pike::SseParser> MakeParser(Ctx* raw,
                                                     std::size_t max_bytes);
  static void CompleteTransfer(const std::shared_ptr<Ctx>& ctx,
                               const pike::WeakHandle<ActiveHttpStreams>& self,
                               const pike::HttpTransferResult& res);

  pike::HttpClient& http_;
  pike::LifetimeOwner<ActiveHttpStreams> lifetime_{this};
  std::unordered_set<pike::OpId> active_ops_{};
};

}  // namespace pike::ai::proto_detail
