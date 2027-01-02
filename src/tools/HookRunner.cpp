#include "pike/tools/HookRunner.hpp"

#include "HookAsyncPool.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StringUtils.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

std::string_view HookEventKindName(HookEventKind kind) noexcept {
  switch (kind) {
    case HookEventKind::kPreToolUse:
      return "pre_tool_use";
    case HookEventKind::kPostToolUse:
      return "post_tool_use";
    case HookEventKind::kUserPromptSubmit:
      return "user_prompt_submit";
    case HookEventKind::kPreCompact:
      return "pre_compact";
    case HookEventKind::kStop:
      return "stop";
  }
  return "pre_tool_use";
}

namespace {

using pike::config::HookErrorPolicy;
using pike::config::HookSource;

constexpr std::size_t kHookMaxStdoutBytes = std::size_t{1} << 20;
constexpr std::size_t kHookMaxStderrBytes = std::size_t{64} << 10;
constexpr auto kHookTerminationGrace = std::chrono::milliseconds{500};
constexpr auto kHookOrphanDrainWindow = std::chrono::milliseconds{200};
// Watchdog margin past deadline: 500ms SIGTERM->SIGKILL grace + 200ms orphan
// pipe drain + 500ms slack for scheduler stalls.
constexpr auto kHookWatchdogMargin = std::chrono::milliseconds{1200};

constexpr std::array<std::string_view, 6> kHookAllowedOutputKeys{{
    "decision",
    "reason",
    "additional_context",
    "system_message",
    "updated_arguments",
    "updated_output",
}};

bool EndsWithHookSuffix(std::string_view text,
                        std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

std::uint32_t InheritedHookDepth() noexcept {
  const char* raw = std::getenv("PIKE_HOOK_DEPTH");
  if (raw == nullptr || *raw == '\0') return 0U;
  const std::string_view sv{raw};
  std::uint32_t depth = 0;
  const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), depth, 10);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) return 0U;
  return std::min(depth, std::uint32_t{1'000'000});
}

std::optional<config::HookDefinition::FileIdentity> Identify(
    const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) return std::nullopt;
  return config::HookDefinition::FileIdentity{.device = st.st_dev,
                                              .inode = st.st_ino};
}

std::string FindHookProgram(const config::HookDefinition& def) {
  const auto& name = def.command.front();
  if (name.contains('/')) return name;
  std::string_view path = "/usr/bin:/bin";
  if (const auto it = def.env.find("PATH"); it != def.env.end()) {
    path = it->second;
  } else if (::environ) {
    for (auto env = ::environ; *env; ++env) {
      const std::string_view entry{*env};
      if (entry.starts_with("PATH=")) {
        path = entry.substr(5);
        break;
      }
    }
  }
  while (!path.empty()) {
    const auto sep = path.find(':');
    const auto dir = path.substr(0, sep);
    if (dir.starts_with('/')) {
      const auto candidate = std::string{dir} + "/" + name;
      if (::access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    if (sep == std::string_view::npos) break;
    path.remove_prefix(sep + 1);
  }
  return {};
}

bool IsToolHookEvent(HookEventKind kind) noexcept {
  return kind == HookEventKind::kPreToolUse ||
         kind == HookEventKind::kPostToolUse;
}

bool IsDenyBlockingEvent(HookEventKind kind) noexcept {
  return kind == HookEventKind::kPreToolUse ||
         kind == HookEventKind::kUserPromptSubmit ||
         kind == HookEventKind::kStop;
}

bool IsValidHookEnvKey(std::string_view key) noexcept {
  return !key.empty() && key.find('=') == std::string_view::npos &&
         key.find('\0') == std::string_view::npos;
}

std::string DefaultHookDisplayName(const config::HookDefinition& def) {
  if (!def.name.empty()) return def.name;
  if (def.command.empty() || def.command.front().empty()) return "hook";
  const std::string& cmd0 = def.command.front();
  const std::size_t slash = cmd0.find_last_of('/');
  return slash == std::string::npos ? cmd0 : cmd0.substr(slash + 1);
}

// `async_policy` strips control/feedback/context entries and never reports
// "blocked": fire-and-forget hooks never apply control effects.
std::string HookCompletedStatusName(const HookRunOutcome& o,
                                    bool async_policy = false) {
  if (o.cancelled || o.hook_error) return "failed";
  if (!async_policy) {
    if (o.decision == HookDecision::kDeny) return "blocked";
    if (!o.feedback.empty()) return "blocked";
  }
  return "completed";
}

std::vector<HookEntry> BuildHookCompletedEntries(const HookRunOutcome& o,
                                                 bool include_context = true) {
  std::vector<HookEntry> entries;
  if (o.cancelled) return entries;
  if (o.hook_error && o.error_warned) {
    entries.push_back(HookEntry{.kind = "warning", .text = o.error_detail});
  } else if (o.hook_error && o.decision == HookDecision::kDeny) {
    entries.push_back(HookEntry{.kind = "error", .text = o.reason});
  }
  if (!o.warning_message.empty()) {
    entries.push_back(HookEntry{.kind = "warning", .text = o.warning_message});
  }
  if (!o.hook_error) {
    if (o.decision == HookDecision::kDeny && !o.reason.empty()) {
      entries.push_back(HookEntry{.kind = "feedback", .text = o.reason});
    } else if (!o.feedback.empty()) {
      entries.push_back(HookEntry{.kind = "feedback", .text = o.feedback});
    }
  }
  if (!o.system_message.empty()) {
    entries.push_back(
        HookEntry{.kind = "system_message", .text = o.system_message});
  }
  if (include_context && !o.additional_context.empty()) {
    entries.push_back(
        HookEntry{.kind = "context", .text = o.additional_context});
  }
  return entries;
}

// Async hooks project system messages and warnings without control effects.
std::vector<HookEntry> BuildAsyncHookCompletedEntries(const HookRunOutcome& o) {
  std::vector<HookEntry> entries =
      BuildHookCompletedEntries(o, /*include_context=*/false);
  std::erase_if(entries, [](const HookEntry& e) {
    return e.kind == "context" || e.kind == "feedback";
  });
  return entries;
}

HookStarted MakeHookStarted(std::string_view hook_run_id,
                            std::string_view event_name,
                            std::string_view progress_tool_id,
                            const config::HookDefinition& def) {
  HookStarted started{};
  started.hook_run_id = std::string{hook_run_id};
  started.event = std::string{event_name};
  started.tool_call_id = std::string{progress_tool_id};
  started.name = DefaultHookDisplayName(def);
  started.source = std::string{config::HookSourceName(def.source)};
  started.status = "running";
  started.duration_ms = 0;
  return started;
}

HookCompleted MakeHookCompleted(const HookStarted& started,
                                const HookRunOutcome& out, bool async_policy) {
  HookCompleted completed{};
  completed.hook_run_id = started.hook_run_id;
  completed.event = started.event;
  completed.tool_call_id = started.tool_call_id;
  completed.name = started.name;
  completed.source = started.source;
  completed.status_message = started.status_message;
  completed.status = HookCompletedStatusName(out, async_policy);
  completed.duration_ms = out.duration_ms;
  completed.entries =
      async_policy ? BuildAsyncHookCompletedEntries(out)
                   : BuildHookCompletedEntries(out, /*include_context=*/true);
  return completed;
}

struct ParsedHookStdout {
  HookDecision decision{HookDecision::kPass};
  std::string reason{};
  std::string system_message{};
  std::string additional_context{};
  std::optional<std::string> updated_arguments_json{};
  std::optional<std::string> updated_output{};
};

pike::Result<std::string> ReadOptionalHookString(pike::json::View root,
                                                 std::string_view key) {
  const pike::json::View v = root.Find(key);
  if (!v) return std::string{};
  const auto s = v.AsString();
  if (!s.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "hook stdout field '" + std::string{key} + "' must be a string");
  }
  return std::string{*s};
}

pike::Result<ParsedHookStdout> ParseHookStdout(std::string_view raw,
                                               HookEventKind event,
                                               bool observer) {
  PIKE_ASSIGN_OR_RETURN(auto doc, pike::json::ParseDoc(raw));
  const pike::json::View root = doc.Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "hook stdout must be a flat JSON object");
  }
  if (pike::Status unknown = root.RejectUnknownKeys(kHookAllowedOutputKeys);
      !unknown.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      unknown.error().message);
  }

  PIKE_TRY(root.RejectDuplicateKeys());
  if (observer) {
    constexpr std::array<std::string_view, 1> kAllowed{"system_message"};
    PIKE_TRY(root.RejectUnknownKeys(kAllowed));
  }
  ParsedHookStdout parsed{};
  const pike::json::View dec = root.Find("decision");
  if (dec) {
    const auto d = dec.AsString();
    if (!d.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "hook stdout field 'decision' must be a string");
    }
    if (*d == "allow") {
      parsed.decision = HookDecision::kAllow;
    } else if (*d == "ask") {
      parsed.decision = HookDecision::kAsk;
    } else if (*d == "deny") {
      parsed.decision = HookDecision::kDeny;
    } else if (*d == "pass") {
      parsed.decision = HookDecision::kPass;
    } else {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "unknown hook decision: '" + std::string{*d} + "'");
    }
  }

  PIKE_ASSIGN_OR_RETURN(parsed.reason, ReadOptionalHookString(root, "reason"));
  PIKE_ASSIGN_OR_RETURN(parsed.system_message,
                        ReadOptionalHookString(root, "system_message"));
  PIKE_ASSIGN_OR_RETURN(parsed.additional_context,
                        ReadOptionalHookString(root, "additional_context"));

  const pike::json::View updated_out = root.Find("updated_output");
  if (updated_out) {
    const auto s = updated_out.AsString();
    if (!s.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "hook stdout field 'updated_output' must be a string");
    }
    parsed.updated_output = std::string{*s};
  }

  const pike::json::View updated_args = root.Find("updated_arguments");
  if (updated_args) {
    if (!updated_args.IsObject()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "hook stdout field 'updated_arguments' must be a "
                        "JSON object");
    }
    parsed.updated_arguments_json = updated_args.AsRawJson();
  }
  const bool pre = event == HookEventKind::kPreToolUse;
  const bool post = event == HookEventKind::kPostToolUse;
  const bool stop = event == HookEventKind::kStop;
  if ((!pre && (parsed.decision == HookDecision::kAllow ||
                parsed.decision == HookDecision::kAsk || updated_args)) ||
      (!post && updated_out) ||
      (!IsDenyBlockingEvent(event) && parsed.decision == HookDecision::kDeny) ||
      (stop && parsed.decision == HookDecision::kPass &&
       root.Contains("additional_context"))) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "unsupported hook output for " + std::string{HookEventKindName(event)});
  }
  return parsed;
}

std::string BuildHookStdinLine(const HookRunRequest& req) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("event", HookEventKindName(req.event_kind));
  w.Field("session_id", req.context.session_id);
  w.Field("turn_id", req.context.turn_id);
  w.Field("cwd", req.context.cwd);
  if (req.context.session_locator.has_value() &&
      !req.context.session_locator->empty()) {
    w.Field("session_locator", *req.context.session_locator);
  } else {
    w.NullField("session_locator");
  }
  w.Field("model", req.context.model);
  w.Field("execution_policy", req.context.execution_policy);
  if (IsToolHookEvent(req.event_kind)) {
    w.Field("tool_call_id", req.tool_call_id.value_or(""));
    if (!req.parent_tool_call_id.empty()) {
      w.Field("parent_tool_call_id", req.parent_tool_call_id);
    } else {
      w.NullField("parent_tool_call_id");
    }
    w.Field("route", req.route);
  }
  const auto write_fields = req.write_event_fields;
  if (write_fields) write_fields(w);
  w.EndObject();
  return w.Finish() + "\n";
}

struct SubprocessResult {
  pike::ProcDriver::ExitReason reason{
      pike::ProcDriver::ExitReason::kSpawnFailed};
  int exit_code{-1};
  int term_signal{0};
  bool incomplete_output{false};
  std::string stdout_data{};
  std::string stderr_data{};
  std::string error_message{};
  bool stdout_overflow{false};
  bool timed_out{false};
  bool cancelled{false};
  bool spawn_failed{false};
  bool stdin_io_error{false};
};

struct HookSubprocessState {
  std::string stdin_data{};
  std::size_t stdin_offset{0};
  bool stdin_done{false};
  std::string stdout_data{};
  std::string stderr_data{};
  bool stdout_overflow{false};
  bool write_error{false};
  std::string write_error_msg{};
  pike::OpId op_id{0};
  bool finished{false};
  bool cancel_requested{false};
  pike::ScopedLoopTimer watchdog{};
  std::function<void(SubprocessResult)> deliver{};

  explicit HookSubprocessState(pike::EventLoop& loop) : watchdog(loop) {}

  void Complete(SubprocessResult res) {
    if (finished) return;
    finished = true;
    watchdog.Cancel();
    stdin_done = true;
    res.stdout_data = std::move(stdout_data);
    res.stderr_data = std::move(stderr_data);
    res.stdout_overflow = stdout_overflow;
    if (write_error && !res.cancelled) {
      res.stdin_io_error = true;
      if (res.error_message.empty()) res.error_message = write_error_msg;
    }
    auto cb = std::move(deliver);
    deliver = {};
    if (cb) cb(std::move(res));
  }
};

void AccumulateHookOutput(HookSubprocessState& st,
                          pike::ProcDriver::Stream stream,
                          std::string_view data) {
  if (st.finished) return;
  std::string& buf = stream == pike::ProcDriver::Stream::kStdout
                         ? st.stdout_data
                         : st.stderr_data;
  const std::size_t cap = stream == pike::ProcDriver::Stream::kStdout
                              ? kHookMaxStdoutBytes
                              : kHookMaxStderrBytes;
  if (buf.size() >= cap) {
    if (stream == pike::ProcDriver::Stream::kStdout) st.stdout_overflow = true;
    return;
  }
  const std::size_t room = cap - buf.size();
  const std::size_t take = std::min(room, data.size());
  buf.append(data.substr(0, take));
  if (data.size() > room && stream == pike::ProcDriver::Stream::kStdout) {
    st.stdout_overflow = true;
  }
}

template <typename ImplT>
void WriteHookStdinChunk(pike::WeakHandle<ImplT> owner,
                         std::shared_ptr<HookSubprocessState> st) {
  ImplT* impl = owner.Get();
  if (impl == nullptr || st->finished || st->stdin_done || st->op_id == 0) {
    return;
  }
  const std::string_view remaining{st->stdin_data.data() + st->stdin_offset,
                                   st->stdin_data.size() - st->stdin_offset};
  auto wr = impl->procs.WriteStdin(st->op_id, remaining);
  if (!wr.has_value()) {
    const auto code = wr.error().code;
    st->stdin_done = true;
    if (code != pike::ErrorCode::kCancelled &&
        code != pike::ErrorCode::kNotFound) {
      st->write_error = true;
      st->write_error_msg = wr.error().message;
    }
    return;
  }
  st->stdin_offset += *wr;
  if (st->stdin_offset >= st->stdin_data.size()) {
    st->stdin_done = true;
    const pike::Status closed = impl->procs.CloseStdin(st->op_id);
    (void)closed;
    return;
  }
  auto arm = impl->procs.SetStdinWritableCallback(
      st->op_id, [owner, st](pike::OpId) { WriteHookStdinChunk(owner, st); });
  if (!arm.has_value()) st->stdin_done = true;
}

std::vector<std::string> BuildHookEnvUnset(
    const std::vector<std::string>& extra_unset) {
  std::set<std::string> keys;
  for (const auto& preset : pike::ai::ProviderPresets()) {
    if (!preset.primary_api_key_env.empty()) {
      keys.insert(std::string{preset.primary_api_key_env});
    }
    if (!preset.fallback_api_key_env.empty()) {
      keys.insert(std::string{preset.fallback_api_key_env});
    }
  }
  for (const auto& k : extra_unset) {
    if (IsValidHookEnvKey(k)) keys.insert(k);
  }
  if (::environ != nullptr) {
    for (char** it = ::environ; *it != nullptr; ++it) {
      const std::string_view entry{*it};
      const std::size_t eq = entry.find('=');
      if (eq == std::string_view::npos) continue;
      const std::string_view key = entry.substr(0, eq);
      if (EndsWithHookSuffix(key, "_API_KEY") ||
          key == "ANTHROPIC_AUTH_TOKEN") {
        keys.insert(std::string{key});
      }
    }
  }
  return {keys.begin(), keys.end()};
}

void AddUniqueSandboxPath(std::vector<std::string>& paths, std::string path) {
  if (path.empty()) return;
  if (std::ranges::find(paths, path) == paths.end()) {
    paths.push_back(std::move(path));
  }
}

std::string ResolveSandboxPath(std::string_view raw, std::string_view cwd) {
  if (!raw.empty() && raw.front() == '/') {
    return std::string{raw};
  }
  return pike::config::ResolvePath(raw, cwd);
}

// Populates `ProcDriver` sandbox settings from the effective Lifecycle Hook
// sandbox configuration. When disabled, leaves `cfg.sandbox` at defaults so
// neither Landlock nor rlimits are applied by `ProcDriver`.
void ApplyHookSandboxToSpawnConfig(
    const config::HookDefinition& def, const HookRunRequest& request,
    pike::ProcDriver::SpawnConfig::SandboxConfig& sandbox) {
  if (!def.sandbox) return;
  sandbox.enabled = true;
  sandbox.require_enforcement = true;
  for (const auto& raw : def.sandbox->writable_paths) {
    AddUniqueSandboxPath(sandbox.writable_paths,
                         ResolveSandboxPath(raw, request.context.cwd));
  }
}

pike::ProcDriver::SpawnConfig BuildHookSpawnConfig(
    const config::HookDefinition& def, const HookRunRequest& request,
    const std::vector<std::string>& env_unset) {
  const HookEventKind event_kind = request.event_kind;
  const HookCommonContext& context = request.context;
  std::map<std::string, std::string> env_map;
  env_map["PIKE_EVENT"] = std::string{HookEventKindName(event_kind)};
  env_map["PIKE_SESSION_ID"] = context.session_id;
  env_map["PIKE_TURN_ID"] = context.turn_id;
  env_map["PIKE_CWD"] = context.cwd;
  env_map["PIKE_HOOK_SOURCE"] = std::string{config::HookSourceName(def.source)};
  env_map["PIKE_HOOK_DEPTH"] = "1";
  if (IsToolHookEvent(event_kind)) {
    env_map["PIKE_TOOL_NAME"] = request.matcher_subject;
  }
  for (const auto& [k, v] : def.env) {
    if (!IsValidHookEnvKey(k) || v.find('\0') != std::string::npos) continue;
    env_map[k] = v;
  }
  pike::ProcDriver::SpawnConfig cfg{};
  cfg.retain_output = false;
  cfg.stdin_pipe = true;
  cfg.merge_stderr = false;
  const std::uint64_t timeout_ms =
      def.timeout_ms > 0U ? def.timeout_ms : std::uint64_t{2000};
  cfg.deadline = pike::EventLoop::Now() +
                 pike::EventLoop::Milliseconds{static_cast<std::int64_t>(
                     std::min<std::uint64_t>(timeout_ms, 86'400'000ULL))};
  cfg.termination_grace = kHookTerminationGrace;
  cfg.orphan_pipe_drain_window = kHookOrphanDrainWindow;
  if (!context.cwd.empty()) cfg.working_directory = context.cwd;
  cfg.env_unset = env_unset;
  for (const auto& [k, v] : env_map) cfg.env_set.emplace_back(k, v);
  ApplyHookSandboxToSpawnConfig(def, request, cfg.sandbox);
  return cfg;
}

HookRunOutcome MakeCancelledHookOutcome(const config::HookDefinition& def,
                                        std::string hook_run_id,
                                        std::uint64_t duration_ms) {
  HookRunOutcome out{};
  out.hook_run_id = std::move(hook_run_id);
  out.name = DefaultHookDisplayName(def);
  out.source = def.source;
  out.decision = HookDecision::kPass;
  out.cancelled = true;
  out.duration_ms = duration_ms;
  return out;
}

// Classifies a finished child process according to the Lifecycle Hook wire
// protocol before applying `on_error`.
HookRunOutcome ClassifyHookSubprocess(const config::HookDefinition& def,
                                      HookEventKind event_kind,
                                      std::string hook_run_id,
                                      const SubprocessResult& proc,
                                      std::uint64_t duration_ms) {
  HookRunOutcome out{};
  out.hook_run_id = std::move(hook_run_id);
  out.name = DefaultHookDisplayName(def);
  out.source = def.source;
  out.duration_ms = duration_ms;

  std::string error_detail;
  if (proc.timed_out || proc.reason == pike::ProcDriver::ExitReason::kTimeout) {
    error_detail =
        "hook timed out after " +
        std::to_string(def.timeout_ms > 0U ? def.timeout_ms : 2000U) + " ms";
  } else if (proc.spawn_failed ||
             proc.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    error_detail = proc.error_message.empty()
                       ? std::string{"failed to spawn hook command"}
                       : proc.error_message;
  } else if (proc.stdin_io_error) {
    error_detail = "failed writing hook stdin: " + proc.error_message;
  } else if (proc.reason == pike::ProcDriver::ExitReason::kUnknown) {
    error_detail = "hook exit status is unknown";
  } else if (proc.reason == pike::ProcDriver::ExitReason::kSignaled) {
    error_detail =
        "hook terminated by signal " + std::to_string(proc.term_signal);
  } else if (proc.reason != pike::ProcDriver::ExitReason::kExited) {
    error_detail = "hook subprocess terminated abnormally";
  } else if (proc.incomplete_output) {
    error_detail = "hook output was incomplete";
  } else if (proc.exit_code == 0) {
    if (proc.stdout_overflow) {
      error_detail = "hook stdout exceeded 1 MiB capture limit";
    } else if (pike::TrimAscii(proc.stdout_data).empty()) {
      out.decision = HookDecision::kPass;
      return out;
    } else {
      auto parsed = ParseHookStdout(proc.stdout_data, event_kind, def.is_async);
      if (!parsed.has_value()) {
        error_detail = "invalid hook stdout: " + parsed.error().message;
      } else {
        out.decision = parsed->decision;
        out.reason = std::move(parsed->reason);
        out.system_message = std::move(parsed->system_message);
        out.additional_context = std::move(parsed->additional_context);
        out.updated_arguments_json = std::move(parsed->updated_arguments_json);
        out.updated_output = std::move(parsed->updated_output);
        if (event_kind == HookEventKind::kPreToolUse &&
            def.source == HookSource::kProject &&
            out.decision == HookDecision::kAllow) {
          out.decision = HookDecision::kPass;
        }
        return out;
      }
    }
  } else if (proc.exit_code == 2) {
    const std::string_view trimmed_err = pike::TrimAscii(proc.stderr_data);
    if (def.is_async) {
      error_detail = "observer exited with code 2";
    } else if (trimmed_err.empty()) {
      error_detail = "hook exited with code 2 but stderr was blank";
    } else {
      out.reason = std::string{trimmed_err};
      if (IsDenyBlockingEvent(event_kind)) {
        out.decision = HookDecision::kDeny;
      } else if (event_kind == HookEventKind::kPreCompact) {
        out.decision = HookDecision::kPass;
        out.warning_message = std::string{trimmed_err};
      } else {
        out.decision = HookDecision::kPass;
        out.feedback = std::string{trimmed_err};
      }
      return out;
    }
  } else {
    error_detail = "hook exited with code " + std::to_string(proc.exit_code);
    const std::string_view err_trim = pike::TrimAscii(proc.stderr_data);
    if (!err_trim.empty()) {
      error_detail += ": " + std::string{err_trim.substr(0, 512U)};
    }
  }

  out.hook_error = true;
  out.error_detail = std::move(error_detail);
  return out;
}

void ApplyHookFailurePolicy(const config::HookDefinition& def,
                            HookEventKind event_kind, HookRunOutcome& out) {
  if (!out.hook_error) return;
  const bool required = !def.is_async && IsDenyBlockingEvent(event_kind) &&
                        (event_kind == HookEventKind::kPreToolUse ||
                         def.on_error != HookErrorPolicy::kWarn);
  if (required) {
    out.decision = HookDecision::kDeny;
    out.reason = "hook '" + out.name + "' error: " + out.error_detail;
  } else {
    out.decision = HookDecision::kPass;
    out.error_warned = true;
  }
}

}  // namespace

struct HookRunner::Impl {
  explicit Impl(pike::EventLoop& lp)
      : loop(lp), procs(lp), async_pool(lp), lifetime(this) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  pike::EventLoop& loop;
  pike::ProcDriver procs;
  AsyncHookPool async_pool;
  std::uint64_t next_hook_run_seq{0};
  pike::CancelSource session_cancel{};
  std::vector<std::string> extra_env_unset{};
  StartedObserver on_started{};
  CompletedObserver on_completed{};
  bool shutdown{false};
  pike::LifetimeOwner<Impl> lifetime{this};

  void Stop() noexcept {
    if (shutdown) return;
    shutdown = true;
    on_started = {};
    on_completed = {};
    async_pool.Shutdown();
    session_cancel.Cancel();
    (void)procs.CancelAll();
    lifetime.Invalidate();
  }

  ~Impl() { Stop(); }
};

HookRunner::HookRunner(pike::EventLoop& loop)
    : impl_(std::make_unique<Impl>(loop)) {}

HookRunner::~HookRunner() { Shutdown(); }

void HookRunner::SetObservers(StartedObserver on_started,
                              CompletedObserver on_completed) {
  impl_->on_started = std::move(on_started);
  impl_->on_completed = std::move(on_completed);
}

void HookRunner::SetExtraEnvUnset(std::vector<std::string> keys) {
  impl_->extra_env_unset = std::move(keys);
}

void HookRunner::Shutdown() noexcept { impl_->Stop(); }

void HookRunner::CancelAll() noexcept { (void)impl_->procs.CancelAll(); }

pike::Status HookRunner::Prepare(config::HooksConfig& hooks) {
  const bool recursive = InheritedHookDepth() > 0;
  for (const auto& slot : config::HookEventSlots()) {
    for (auto& def : hooks.*slot.member) {
      if (recursive) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "PIKE_HOOK_DEPTH set with active Hooks. Use "
                          "--no-hooks for recursive Pike runs");
      }
      if (def.command.empty() || def.command.front().empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "empty Hook command");
      }
      def.source_identity = Identify(def.source_path);
      def.directory_identity = Identify(
          std::filesystem::path{def.source_path}.parent_path().string());
      def.command.front() = FindHookProgram(def);
      def.program_identity = Identify(def.command.front());
    }
  }
  return pike::Ok();
}

pike::Task<HookRunOutcome> HookRunner::RunOneHookTask(
    pike::WeakHandle<Impl> owner, std::string hook_run_id,
    config::HookDefinition def, const HookRunRequest& request,
    std::string stdin_line, std::vector<std::string> extra_env_unset) {
  const HookEventKind event_kind = request.event_kind;
  const pike::CancelToken token = request.cancel_token;
  const auto start_time = EventLoop::Now();
  if (token.IsCancelled()) {
    co_return MakeCancelledHookOutcome(def, std::move(hook_run_id), 0U);
  }

  const bool recursive = InheritedHookDepth() > 0;
  const bool changed =
      !def.source_path.empty() &&
      (!def.source_identity || !def.directory_identity ||
       !def.program_identity ||
       def.source_identity != Identify(def.source_path) ||
       def.directory_identity !=
           Identify(
               std::filesystem::path{def.source_path}.parent_path().string()) ||
       def.program_identity != Identify(def.command.front()));
  if (recursive || changed) {
    HookRunOutcome out{
        .hook_run_id = std::move(hook_run_id),
        .name = DefaultHookDisplayName(def),
        .source = def.source,
        .hook_error = true,
        .error_detail =
            recursive ? "recursive Hook execution requires --no-hooks"
                      : "Hook source or executable is missing or changed"};
    ApplyHookFailurePolicy(def, event_kind, out);
    co_return out;
  }
  pike::CancelSource linked_cancel{};
  CancelToken::Registration external_reg{};
  CancelToken::Registration session_reg{};
  if (token.CanBeCancelled()) {
    external_reg =
        token.OnCancel([&linked_cancel]() { linked_cancel.Cancel(); });
  }
  {
    Impl* impl0 = owner.Get();
    if (impl0 == nullptr) {
      co_return MakeCancelledHookOutcome(def, std::move(hook_run_id), 0U);
    }
    const pike::CancelToken session_tok = impl0->session_cancel.Token();
    if (session_tok.CanBeCancelled()) {
      session_reg =
          session_tok.OnCancel([&linked_cancel]() { linked_cancel.Cancel(); });
    }
  }
  if (linked_cancel.IsCancelled()) {
    co_return MakeCancelledHookOutcome(def, std::move(hook_run_id), 0U);
  }

  Impl* live_at_start = owner.Get();
  if (live_at_start == nullptr) {
    co_return MakeCancelledHookOutcome(def, std::move(hook_run_id), 0U);
  }
  auto st = std::make_shared<HookSubprocessState>(live_at_start->loop);
  st->stdin_data = std::move(stdin_line);

  const std::vector<std::string> env_unset = BuildHookEnvUnset(extra_env_unset);
  auto spawn_cfg = BuildHookSpawnConfig(def, request, env_unset);
  const std::uint64_t timeout_ms =
      def.timeout_ms > 0U ? def.timeout_ms : std::uint64_t{2000};

  auto sub = co_await pike::AwaitAsyncOp<SubprocessResult>(
      [owner, st, argv = def.command, spawn_cfg = std::move(spawn_cfg),
       timeout_ms](auto on_complete) mutable -> pike::AsyncOp {
        st->deliver = [on_complete](SubprocessResult r) mutable {
          on_complete(std::move(r));
        };
        Impl* impl = owner.Get();
        if (impl == nullptr) {
          SubprocessResult r{};
          r.cancelled = true;
          r.reason = pike::ProcDriver::ExitReason::kCancelled;
          st->Complete(std::move(r));
          return {};
        }
        auto spawned = impl->procs.Spawn(
            std::move(argv), std::move(spawn_cfg),
            [st](pike::ProcDriver::Stream stream, std::string_view data) {
              AccumulateHookOutput(*st, stream, data);
            },
            [owner, st](pike::OpId, const pike::ProcDriver::Outcome& out) {
              SubprocessResult r{};
              r.reason = out.reason;
              r.exit_code = out.exit_code;
              r.term_signal = out.term_signal;
              r.incomplete_output = out.orphaned_pipe;
              r.timed_out =
                  out.reason == pike::ProcDriver::ExitReason::kTimeout;
              r.cancelled =
                  out.reason == pike::ProcDriver::ExitReason::kCancelled ||
                  st->cancel_requested;
              if (out.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
                r.spawn_failed = true;
                r.error_message = out.spawn_error.has_value()
                                      ? out.spawn_error->message
                                      : out.SpawnError().message;
              }
              st->Complete(std::move(r));
            });
        if (!spawned.has_value()) {
          SubprocessResult r{};
          r.spawn_failed = true;
          r.reason = pike::ProcDriver::ExitReason::kSpawnFailed;
          r.error_message = spawned.error().message;
          st->Complete(std::move(r));
          return {};
        }
        st->op_id = *spawned;
        WriteHookStdinChunk(owner, st);
        if (!st->finished) {
          const auto watchdog_delay =
              std::chrono::milliseconds{static_cast<std::int64_t>(
                  std::min<std::uint64_t>(timeout_ms, 86'400'000ULL))} +
              kHookWatchdogMargin;
          st->watchdog.ScheduleAfter(
              watchdog_delay,
              [weak_st = std::weak_ptr<HookSubprocessState>(st), owner]() {
                auto locked = weak_st.lock();
                if (!locked || locked->finished) return;
                if (Impl* live = owner.Get();
                    live != nullptr && locked->op_id != 0) {
                  (void)live->procs.Cancel(locked->op_id);
                }
                SubprocessResult r{};
                if (locked->cancel_requested) {
                  r.cancelled = true;
                  r.reason = pike::ProcDriver::ExitReason::kCancelled;
                } else {
                  r.timed_out = true;
                  r.reason = pike::ProcDriver::ExitReason::kTimeout;
                  r.error_message = "hook process group did not settle";
                }
                locked->Complete(std::move(r));
              });
        }
        return pike::AsyncOp{
            .op = st->op_id, .cancel = [owner, st]() mutable {
              if (st->finished) return;
              st->cancel_requested = true;
              if (Impl* live = owner.Get(); live != nullptr && st->op_id != 0) {
                (void)live->procs.Cancel(st->op_id);
              }
              SubprocessResult r{};
              r.cancelled = true;
              r.reason = pike::ProcDriver::ExitReason::kCancelled;
              st->Complete(std::move(r));
            }};
      },
      []() -> SubprocessResult {
        SubprocessResult r{};
        r.cancelled = true;
        r.reason = pike::ProcDriver::ExitReason::kCancelled;
        return r;
      },
      linked_cancel.Token(), pike::AsyncCancelMode::kImmediate);

  const std::uint64_t duration_ms =
      static_cast<std::uint64_t>(std::max<std::int64_t>(
          0, std::chrono::duration_cast<std::chrono::milliseconds>(
                 EventLoop::Now() - start_time)
                 .count()));
  if (token.IsCancelled() || sub.cancelled) {
    co_return MakeCancelledHookOutcome(def, std::move(hook_run_id),
                                       duration_ms);
  }
  auto outcome = ClassifyHookSubprocess(def, event_kind, std::move(hook_run_id),
                                        sub, duration_ms);
  ApplyHookFailurePolicy(def, event_kind, outcome);
  co_return outcome;
}

// Self-contained input for one background (`async: true`) Lifecycle Hook run.
// Built eagerly on the reactor thread at dispatch time so queued tasks never
// touch caller-owned callbacks or stack context after `RunSync` returns.
struct HookRunner::AsyncInput {
  std::string hook_run_id{};
  // Self-contained snapshot of hook-run inputs; `cancel_token` is rebound to
  // the session cancel token and caller callbacks are cleared.
  HookRunRequest request{};
  config::HookDefinition def{};
  std::string stdin_line{};
  std::string progress_tool_id{};
  std::vector<std::string> extra_env_unset{};
};

pike::Task<void> HookRunner::RunAsyncHookTask(pike::WeakHandle<Impl> owner,
                                              AsyncInput input) {
  Impl* impl = owner.Get();
  if (impl == nullptr || impl->shutdown || impl->session_cancel.IsCancelled()) {
    co_return;
  }
  const pike::CancelToken session_tok = impl->session_cancel.Token();

  const HookStarted started = MakeHookStarted(
      input.hook_run_id, HookEventKindName(input.request.event_kind),
      input.progress_tool_id, input.def);
  const std::string hook_run_id = input.hook_run_id;

  auto on_started = impl->on_started;
  if (on_started) on_started(started);

  impl = owner.Get();
  if (impl == nullptr || impl->shutdown || session_tok.IsCancelled()) {
    co_return;
  }

  HookRunOutcome out = co_await RunOneHookTask(
      owner, hook_run_id, input.def, input.request, std::move(input.stdin_line),
      std::move(input.extra_env_unset));

  impl = owner.Get();
  if (impl != nullptr && !impl->shutdown) {
    const HookCompleted completed =
        MakeHookCompleted(started, out, /*async_policy=*/true);
    auto on_completed = impl->on_completed;
    if (on_completed) on_completed(completed);
  }
  co_return;
}

pike::Task<HookRunSummary> HookRunner::RunSyncTask(pike::WeakHandle<Impl> owner,
                                                   HookRunRequest request) {
  HookRunSummary summary{};
  Impl* impl = owner.Get();
  if (impl == nullptr || impl->shutdown) {
    summary.cancelled = true;
    co_return summary;
  }

  std::vector<config::HookDefinition> matching;
  std::vector<config::HookDefinition> async_defs;
  for (const auto& def : request.hooks) {
    if (!def.Matches(request.matcher_subject, request.mcp_service) &&
        !std::ranges::any_of(request.batch_operations,
                             [&](auto name) { return def.Matches(name); }))
      continue;
    if (def.is_async) {
      async_defs.push_back(def);
    } else {
      matching.push_back(def);
    }
  }
  if (matching.empty() && async_defs.empty()) co_return summary;
  std::vector<std::string> extra_env_unset = impl->extra_env_unset;
  for (const auto& key : request.extra_env_unset) {
    extra_env_unset.push_back(key);
  }

  // Fire-and-forget handoff before the sync loop: async hooks never enter
  // `summary.outcomes`, `on_hook_completed`, or `stop_when`, and bind only to
  // `session_cancel` (session close), never `request.cancel_token` (Interrupt).
  for (auto& def : async_defs) {
    Impl* cur = owner.Get();
    if (cur == nullptr || cur->shutdown) break;
    AsyncInput item{};
    item.hook_run_id = "hook_" + std::to_string(++cur->next_hook_run_seq);
    item.request = request;
    item.request.cancel_token = cur->session_cancel.Token();
    item.request.write_event_fields = {};
    item.request.on_hook_completed = {};
    item.request.stop_when = {};
    item.def = std::move(def);
    // Call write_event_fields fresh per hook synchronously on the EventLoop
    // while the caller's frame/context is guaranteed alive (queued async
    // tasks must never invoke caller callbacks after RunSync returns).
    item.stdin_line = BuildHookStdinLine(request);
    item.progress_tool_id =
        IsToolHookEvent(request.event_kind)
            ? (request.tool_call_id.has_value() ? *request.tool_call_id : "")
            : std::string{};
    item.extra_env_unset = extra_env_unset;
    cur->async_pool.Submit(RunAsyncHookTask(owner, std::move(item)));
  }
  if (matching.empty()) co_return summary;

  for (const auto& def : matching) {
    Impl* cur = owner.Get();
    if (cur == nullptr || cur->shutdown || request.cancel_token.IsCancelled()) {
      summary.cancelled = true;
      co_return summary;
    }
    impl = cur;
    const std::string hook_run_id =
        "hook_" + std::to_string(++impl->next_hook_run_seq);
    const std::string progress_tool_id =
        IsToolHookEvent(request.event_kind)
            ? (request.tool_call_id.has_value() ? *request.tool_call_id : "")
            : std::string{};

    const HookStarted started =
        MakeHookStarted(hook_run_id, HookEventKindName(request.event_kind),
                        progress_tool_id, def);

    auto on_started = impl->on_started;
    if (on_started) on_started(started);
    impl = owner.Get();
    if (impl == nullptr || impl->shutdown ||
        request.cancel_token.IsCancelled()) {
      summary.cancelled = true;
      co_return summary;
    }

    std::string stdin_line = BuildHookStdinLine(request);
    HookRunOutcome out =
        co_await RunOneHookTask(owner, hook_run_id, def, request,
                                std::move(stdin_line), extra_env_unset);

    impl = owner.Get();
    if (impl != nullptr) {
      const HookCompleted completed =
          MakeHookCompleted(started, out, /*async_policy=*/false);
      auto on_completed = impl->on_completed;
      if (on_completed) on_completed(completed);
    }

    const bool hook_cancelled = out.cancelled;
    summary.outcomes.push_back(std::move(out));
    const auto& last = summary.outcomes.back();
    const auto notify_done = request.on_hook_completed;
    if (notify_done) notify_done(last);
    const auto should_stop = request.stop_when;
    if (should_stop && should_stop(last)) {
      co_return summary;
    }
    if (request.cancel_token.IsCancelled() || hook_cancelled) {
      summary.cancelled = true;
      co_return summary;
    }
  }
  co_return summary;
}

pike::Task<HookRunSummary> HookRunner::RunSync(HookRunRequest request) {
  return RunSyncTask(impl_->lifetime.Weak(), std::move(request));
}

}  // namespace pike::tools
