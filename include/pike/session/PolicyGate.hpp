#pragma once

#include "pike/support/LinuxSandbox.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>

namespace pike::session {

enum class PolicyAction : std::uint8_t {
  kAllow = 0,
  kAsk,
  kDeny,
};

struct PolicyVerdict {
  PolicyAction action{PolicyAction::kAllow};
  std::string risk_category{};
  std::string reason{};
  std::string summary{};

  bool operator==(const PolicyVerdict&) const = default;
};

enum class ApprovalDecision : std::uint8_t {
  kApproveOnce = 0,
  kApproveForSession,
  kReject,
};

enum class ApprovalPolicyMode : std::uint8_t {
  kInteractiveAsk = 0,
  kAutoApprove,
  kFailClosedDeny,
};

// Evaluates tool calls against workspace, sandbox, and command-safety rules
// before execution (ADR-0001).
class PolicyGate {
 public:
  explicit PolicyGate(
      ApprovalPolicyMode mode = ApprovalPolicyMode::kInteractiveAsk,
      pike::LinuxSandboxSpec sandbox = {});

  void SetMode(ApprovalPolicyMode mode) noexcept { mode_ = mode; }
  [[nodiscard]] ApprovalPolicyMode Mode() const noexcept { return mode_; }

  void SetSandboxSpec(pike::LinuxSandboxSpec sandbox);
  [[nodiscard]] const pike::LinuxSandboxSpec& SandboxSpec() const noexcept {
    return sandbox_;
  }

  [[nodiscard]] PolicyVerdict Evaluate(std::string_view tool_name,
                                       std::string_view arguments_json) const;

  void RecordDecision(std::string_view risk_category,
                      ApprovalDecision decision);
  void ResetSessionApprovals();

 private:
  ApprovalPolicyMode mode_{ApprovalPolicyMode::kInteractiveAsk};
  pike::LinuxSandboxSpec sandbox_{};
  std::unordered_set<std::string> approved_categories_{};
};

}  // namespace pike::session
