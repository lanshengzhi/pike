#include "KeepAwake.hpp"

#include <cctype>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

std::string ToLowerAscii(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char ch : value) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::optional<std::string> ReadEnv(const EnvLookup& lookup,
                                   std::string_view key) {
  if (lookup) {
    return lookup(key);
  }
  const std::string owned{key};
  const char* val = std::getenv(owned.c_str());
  if (val == nullptr) {
    return std::nullopt;
  }
  return std::string{val};
}

std::optional<std::string> ResolveAbsoluteExecutable(
    const std::vector<std::string>& candidates) {
  for (const std::string& path : candidates) {
    if (!path.empty() && path.front() == '/' &&
        ::access(path.c_str(), X_OK) == 0) {
      return path;
    }
  }
  return std::nullopt;
}

std::vector<std::string> DefaultInhibitArgv(std::string_view inhibit_path,
                                            std::string_view sleep_path,
                                            bool use_no_ask_password) {
  std::vector<std::string> argv;
  argv.reserve(8);
  argv.emplace_back(inhibit_path);
  if (use_no_ask_password) {
    argv.emplace_back("--no-ask-password");
  }
  argv.emplace_back("--what=idle");
  argv.emplace_back("--mode=block");
  argv.emplace_back("--who=pike");
  argv.emplace_back("--why=pike is running a turn");
  argv.emplace_back(sleep_path);
  // INT32_MAX seconds; Release() cancels the subprocess when the turn ends.
  argv.emplace_back("2147483647");
  return argv;
}

}  // namespace

KeepAwake::KeepAwake(pike::EventLoop& loop, KeepAwakeConfig config)
    : procs_(loop), config_(std::move(config)) {}

KeepAwake::~KeepAwake() noexcept { Release(); }

bool KeepAwake::IsEnabled() const {
  const bool tty = config_.is_tty.value_or(::isatty(STDOUT_FILENO) == 1);
  if (!tty) {
    return false;
  }
  const auto raw = ReadEnv(config_.env_lookup, "PIKE_KEEP_AWAKE");
  if (!raw.has_value() || raw->empty()) {
    return true;
  }
  const std::string lower = ToLowerAscii(*raw);
  return lower != "0" && lower != "false" && lower != "off";
}

void KeepAwake::Acquire() {
  if (!IsEnabled() || held_) {
    return;
  }
  held_ = true;
  SpawnInhibitor(/*use_no_ask_password=*/!no_ask_password_unsupported_);
}

void KeepAwake::Release() noexcept {
  held_ = false;
  if (active_op_ != 0) {
    const pike::OpId op = active_op_;
    active_op_ = 0;
    (void)procs_.Cancel(op);
  }
}

void KeepAwake::SpawnInhibitor(bool use_no_ask_password) {
  const auto inhibit_path =
      ResolveAbsoluteExecutable(config_.inhibit_candidates);
  const auto sleep_path = ResolveAbsoluteExecutable(config_.sleep_candidates);
  if (!inhibit_path.has_value() || !sleep_path.has_value()) {
    return;
  }

  std::vector<std::string> argv =
      config_.argv_builder
          ? config_.argv_builder(*inhibit_path, *sleep_path,
                                 use_no_ask_password)
          : DefaultInhibitArgv(*inhibit_path, *sleep_path, use_no_ask_password);
  if (argv.empty() || argv.front().empty() || argv.front().front() != '/') {
    return;
  }

  pike::ProcDriver::SpawnConfig spawn_cfg;
  spawn_cfg.retain_output = false;
  auto spawned = procs_.Spawn(
      std::move(argv), spawn_cfg, {},
      [this](pike::OpId op, const pike::ProcDriver::Outcome& outcome) {
        OnChildExit(op, outcome);
      });
  if (!spawned.has_value()) {
    return;
  }
  active_op_ = *spawned;
  spawned_with_no_ask_password_ = use_no_ask_password;
  ++spawn_count_;
}

void KeepAwake::OnChildExit(pike::OpId op,
                            const pike::ProcDriver::Outcome& outcome) {
  if (op != active_op_) {
    return;
  }
  active_op_ = 0;

  // systemd-inhibit gained --no-ask-password in systemd v257. If it exits
  // non-zero on the first attempt with --no-ask-password while the turn is
  // still active, fall back once without the flag on the reactor thread.
  if (held_ && spawned_with_no_ask_password_ && !no_ask_password_unsupported_ &&
      outcome.reason == pike::ProcDriver::ExitReason::kExited &&
      outcome.exit_code != 0) {
    no_ask_password_unsupported_ = true;
    SpawnInhibitor(/*use_no_ask_password=*/false);
  }
}

}  // namespace pike::tui
