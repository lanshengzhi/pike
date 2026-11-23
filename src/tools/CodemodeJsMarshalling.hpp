#pragma once

#include "CodemodeSandbox.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <quickjs.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::detail {

inline constexpr std::size_t kMaxStoreValueChars =
    std::size_t{256} * std::size_t{1024};
inline constexpr std::size_t kMaxStoreTotalChars =
    std::size_t{1024} * std::size_t{1024};
inline constexpr std::size_t kMaxOutputChars =
    std::size_t{16} * std::size_t{1024} * std::size_t{1024};
inline constexpr std::size_t kMaxOutputItems = 100'000u;

enum class PendingKind : std::uint8_t {
  kTool = 0,
  kModelClassify,
  kModelGenerateImages,
};

struct PendingCall {
  PendingKind kind{PendingKind::kTool};
  std::string name{};
  std::string provider{};
  std::string model_id{};
  std::string arguments{};
  JSValue resolve{JS_UNDEFINED};
  JSValue reject{JS_UNDEFINED};
  pike::AsyncOp operation{};
  CodemodeHostOutcome outcome{};
  bool done{false};
  bool settled{false};
  bool cancelled{false};
};

struct RunState : std::enable_shared_from_this<RunState> {
  pike::EventLoop* loop{nullptr};
  CodemodeHostInvoker invoker{};
  std::vector<CodemodeToolDescriptor> tools{};
  std::optional<CodemodeModelBridge> models{};
  pike::EventLoop::Deadline deadline{};
  std::chrono::milliseconds budget{0};
  bool timed_out{false};
  bool cancelled{false};
  bool exited{false};
  bool output_limit_exceeded{false};
  pike::OpId active_pump_group{0};
  std::size_t host_calls{0};
  std::size_t output_chars{0};
  std::size_t output_items{0};
  std::vector<CodemodeOutputItem> output{};
  std::vector<std::shared_ptr<PendingCall>> pending{};
};

[[nodiscard]] std::string ModelInfoToJson(const pike::ai::ModelInfo& m);

[[nodiscard]] std::string BuildToolsJson(
    const std::vector<CodemodeToolDescriptor>& tools);

[[nodiscard]] std::string BuildModelsJson(const CodemodeModelBridge& bridge);

[[nodiscard]] std::string JsValueToString(JSContext* ctx, JSValueConst value);

[[nodiscard]] std::string ErrorText(JSContext* ctx, JSValueConst reason);

[[nodiscard]] bool LooksLikeOutOfMemory(std::string_view text);

[[nodiscard]] bool LooksLikeIllegalReturn(std::string_view text);

[[nodiscard]] bool IsExitSentinel(JSContext* ctx, JSValueConst value);

[[nodiscard]] pike::Status CancelledStatus();

[[nodiscard]] pike::Status TimeoutStatus(const RunState& state);

[[nodiscard]] pike::Status MemoryStatus(const CodemodeSandboxConfig& config);

[[nodiscard]] pike::Status StatusFromReason(JSContext* ctx, JSValueConst reason,
                                            std::string_view context,
                                            bool timed_out);

[[nodiscard]] pike::Status CurrentExceptionStatus(JSContext* ctx,
                                                  std::string_view context,
                                                  bool timed_out);

[[nodiscard]] std::string TakeExceptionText(JSContext* ctx);

void ClearPendingException(JSContext* ctx);

[[nodiscard]] JSValue MakeRejectedPromise(JSContext* ctx, JSValueConst reason);

[[nodiscard]] JSValue MakeHostError(JSContext* ctx,
                                    const CodemodeHostOutcome& outcome);

[[nodiscard]] CodemodeStoreWrites ReadStoreWrites(JSContext* ctx);

[[nodiscard]] pike::Result<std::pair<std::string, bool>> SerializeCompletion(
    JSContext* ctx, JSValueConst value);

[[nodiscard]] pike::Status SettleCall(JSContext* ctx, PendingCall& call);

}  // namespace pike::tools::detail
