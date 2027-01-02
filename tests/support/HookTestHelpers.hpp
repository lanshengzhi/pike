#pragma once

#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/syscall.h>
#endif
#if defined(__linux__) && __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#endif

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace pike::test {

// Shared helpers for Lifecycle Hook test suites. All functions are inline so
// the header is safe to include across non-unity and unity TUs alike.

inline bool HookFileExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::path{p}, ec);
}

// Writes an executable `#!/usr/bin/env python3` (`python == true`) or
// `#!/bin/sh` hook script into `dir` and returns its absolute path.
inline std::string WriteHookTestScript(const std::string& dir,
                                       std::string_view name,
                                       std::string_view body,
                                       bool python = false) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = python ? "#!/usr/bin/env python3\n" : "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

// True when `pid` is no longer a live process (missing, zombie, or dead).
inline bool HookProcessGone(pid_t pid) {
  if (pid <= 1) return true;
  const auto stat_text =
      pike::ReadFileToString("/proc/" + std::to_string(pid) + "/stat");
  if (!stat_text.has_value()) return true;
  const std::size_t rp = stat_text->rfind(')');
  if (rp == std::string::npos || rp + 2 >= stat_text->size()) return true;
  const char state = (*stat_text)[rp + 2];
  return state == 'Z' || state == 'X';
}

// Builds one flat hook entry JSON object with `command: [script]`, optional
// `matcher`, optional `env`, and raw extra JSON fields merged in.
inline std::string BuildHookJsonConfig(
    std::string_view name, const std::string& script,
    std::string_view matcher = {}, std::string_view extra_fields = {},
    const std::map<std::string, std::string>& env_kv = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  if (!matcher.empty()) {
    w.BeginArray("match");
    while (!matcher.empty()) {
      auto sep = matcher.find('|');
      w.Elem(matcher.substr(0, sep));
      if (sep == std::string_view::npos) break;
      matcher.remove_prefix(sep + 1);
    }
    w.EndArray();
  }
  w.StrArrayField("command", std::vector<std::string>{script});
  if (!env_kv.empty()) {
    w.BeginObject("env");
    for (const auto& [k, v] : env_kv) w.Field(k, v);
    w.EndObject();
  }
  if (!extra_fields.empty()) {
    const auto extra = pike::json::ParseDoc(extra_fields);
    REQUIRE(extra.has_value());
    if (extra.has_value() && extra->Root().IsObject()) {
      auto it = extra->Root().ObjectIter();
      while (it.Next()) w.RawField(it.Key(), it.Value().AsRawJson());
    }
  }
  w.EndObject();
  return w.Finish();
}

// Builds `{"hooks":{"<event>":[...entries]}}` from pre-serialized hook entries.
inline std::string HookConfigFileBody(const std::vector<std::string>& entries,
                                      std::string_view event = "pre_tool_use") {
  std::string out = "{\"hooks\":{\"";
  out.append(event);
  out.append("\":[");
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}}");
  return out;
}

inline const pike::session::ToolExecutionRecord* MustHookToolRecord(
    const pike::session::ReadModelBase& snap, std::string_view call_id) {
  const pike::session::ToolExecutionRecord* found = nullptr;
  for (const auto& e : snap.records) {
    if (!e.record) continue;
    if (const auto* r =
            std::get_if<pike::session::ToolExecutionRecord>(e.record.get());
        r != nullptr && r->tool_call_id == call_id) {
      found = r;
      break;
    }
  }
  REQUIRE(found != nullptr);
  return found;
}

inline const pike::ai::ModelMessage* FindToolResultMessage(
    const pike::ai::InferenceRequest& req, std::string_view call_id) {
  for (const auto& m : req.messages) {
    if (m.role == pike::ai::MessageRole::kTool && m.tool_call_id == call_id) {
      return &m;
    }
  }
  return nullptr;
}

inline std::vector<pike::json::Value> ReadHookJsonLines(
    const std::string& path) {
  std::vector<pike::json::Value> out;
  const std::string text = ReadFileOrEmpty(path);
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line{
        text.data() + pos, (nl == std::string::npos ? text.size() : nl) - pos};
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
      out.push_back(ParseJson(line));
    }
  }
  return out;
}

inline bool HookLandlockAbiSupported() {
#if defined(__linux__) && defined(SYS_landlock_create_ruleset) && \
    defined(LANDLOCK_CREATE_RULESET_VERSION)
  const long abi =
      ::syscall(SYS_landlock_create_ruleset, nullptr, 0UL,
                static_cast<unsigned long>(LANDLOCK_CREATE_RULESET_VERSION));
  return abi >= 1;
#else
  return false;
#endif
}

inline bool HookHasEntry(const std::vector<pike::tools::HookEntry>& entries,
                         std::string_view kind,
                         std::string_view text_needle = {}) {
  for (const auto& e : entries) {
    if (e.kind == kind && (text_needle.empty() ||
                           e.text.find(text_needle) != std::string::npos)) {
      return true;
    }
  }
  return false;
}

inline bool HookAnyEntryKind(const std::vector<pike::tools::HookEntry>& entries,
                             std::string_view kind) {
  for (const auto& e : entries) {
    if (e.kind == kind) return true;
  }
  return false;
}

inline void PumpHooksBriefly(EventLoop& loop,
                             std::chrono::milliseconds duration) {
  const auto deadline = EventLoop::Now() + duration;
  while (EventLoop::Now() < deadline) {
    (void)PumpTick(loop, deadline, std::chrono::milliseconds{20});
  }
}

// Standard ToolPipeline config used by hook session fixtures (codemode,
// tool_call, tool_search, edit_many enabled on top of default tools).
inline pike::tools::ToolPipeline::Config MakeHookToolPipelineConfig(
    const std::string& ws, const std::string& artifacts_dir = {}) {
  pike::tools::ToolPipeline::Config pc{};
  pc.workspace_root = ws;
  pc.artifacts_dir = artifacts_dir;
  pc.selection.cli_tools = {"+codemode", "+tool_call", "+tool_search",
                            "+edit_many"};
  return pc;
}

// Standard SessionCoordinator config reading user hooks from `cdir` and
// workspace resources from `ws`.
inline pike::session::SessionCoordinator::Config MakeHookSessionConfig(
    const std::string& ws, const std::string& cdir,
    pike::tools::ExecutionPolicy policy, bool allow_interactions = true,
    std::optional<bool> project_trust = false) {
  pike::session::SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.execution_policy = std::move(policy);
  cfg.allow_interactions = allow_interactions;
  pike::config::ResourceLoaderOptions ro{};
  ro.cwd = ws;
  ro.config_dir = cdir;
  ro.project_trust_override = project_trust;
  cfg.resources = ro;
  return cfg;
}

// Submits a prompt and pumps `loop` until the Prompt Run settles (or timeout).
inline bool SubmitHookPromptAndWait(
    EventLoop& loop, pike::session::SessionCoordinator* coord,
    std::string_view text = "go",
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  if (coord == nullptr) return false;
  if (!coord->Submit(pike::session::SubmitPrompt{.prompt = std::string{text}})
           .has_value()) {
    return false;
  }
  return PumpUntil(loop, [coord] { return coord->turn_settled(); }, timeout);
}

}  // namespace pike::test
