#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/HookRunner.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace hook_async_pool_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::config::HookErrorPolicy;
using pike::config::HookSource;
using pike::tools::HookCompleted;
using pike::tools::HookDecision;
using pike::tools::HookEntry;
using pike::tools::HookEventKind;
using pike::tools::HookRunner;
using pike::tools::HookRunOutcome;
using pike::tools::HookRunRequest;
using pike::tools::HookRunSummary;
using pike::tools::HookStarted;

bool ExistsFile(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

std::string WriteScript(const std::string& dir, std::string_view name,
                        std::string_view body, bool python = false) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = python ? "#!/usr/bin/env python3\n" : "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

pike::config::HookDefinition MakeAsyncHook(const std::string& script,
                                           std::string name,
                                           std::uint64_t timeout_ms = 5000) {
  pike::config::HookDefinition def{};
  def.name = std::move(name);
  def.command = {script};
  def.timeout_ms = timeout_ms;
  def.is_async = true;
  def.source = HookSource::kUser;
  return def;
}

HookRunRequest MakeRequest(std::vector<pike::config::HookDefinition> hooks,
                           const std::string& cwd) {
  HookRunRequest req{};
  req.event_kind = HookEventKind::kPreToolUse;
  req.hooks = std::move(hooks);
  req.matcher_subject = "bash";
  req.tool_call_id = std::string{"call-async-1"};
  req.context.session_id = "sess-async-test";
  req.context.turn_id = "turn-async-test";
  req.context.cwd = cwd;
  req.context.model = "mock-model";
  req.context.execution_policy = "full_access";
  return req;
}

bool HasEntry(const std::vector<HookEntry>& entries, std::string_view kind,
              std::string_view text = {}) {
  for (const auto& e : entries) {
    if (e.kind == kind &&
        (text.empty() || e.text.find(text) != std::string::npos)) {
      return true;
    }
  }
  return false;
}

bool AnyEntryKind(const std::vector<HookEntry>& entries,
                  std::string_view kind) {
  return std::ranges::any_of(
      entries, [&](const HookEntry& e) { return e.kind == kind; });
}

const HookCompleted* FindCompletedByName(const std::vector<HookCompleted>& list,
                                         std::string_view name) {
  for (const auto& c : list) {
    if (c.name == name) return &c;
  }
  return nullptr;
}

const HookStarted* FindStartedByName(const std::vector<HookStarted>& list,
                                     std::string_view name) {
  for (const auto& s : list) {
    if (s.name == name) return &s;
  }
  return nullptr;
}

bool ProcessGone(pid_t pid) {
  if (pid <= 1) return true;
  auto stat_text =
      pike::ReadFileToString("/proc/" + std::to_string(pid) + "/stat");
  if (!stat_text.has_value()) return true;
  const std::size_t rp = stat_text->rfind(')');
  if (rp == std::string::npos || rp + 2 >= stat_text->size()) return true;
  const char state = (*stat_text)[rp + 2];
  return state == 'Z' || state == 'X';
}

std::vector<pid_t> ReadPidFiles(const std::string& dir, std::size_t count) {
  std::vector<pid_t> pids;
  for (std::size_t i = 0; i < count; ++i) {
    const std::string path = dir + "/pid_" + std::to_string(i);
    if (!ExistsFile(path)) continue;
    const std::string raw{pike::TrimAscii(ReadFileOrEmpty(path))};
    if (raw.empty()) continue;
    pids.push_back(static_cast<pid_t>(std::strtol(raw.c_str(), nullptr, 10)));
  }
  return pids;
}

void PumpBriefly(EventLoop& loop, std::chrono::milliseconds duration) {
  const auto deadline = EventLoop::Now() + duration;
  while (EventLoop::Now() < deadline) {
    (void)PumpTick(loop, deadline, std::chrono::milliseconds{20});
  }
}

}  // namespace hook_async_pool_test

TEST_CASE(
    "HookAsyncPool: RunSync partitions async hooks out of outcomes and "
    "ignores control/context effects") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string sync_done = root.Path() + "/sync-done";
  const std::string async_done = root.Path() + "/async-done";
  const std::string sync_script = WriteScript(
      root.Path(), "sync.sh",
      "touch \"" + sync_done +
          "\"\necho '{\"system_message\":\"sync ok\",\"additional_context\":"
          "\"SYNC_CTX_OK\"}'\n");
  const std::string async_script = WriteScript(
      root.Path(), "async.sh",
      "cat >/dev/null\nsleep 0.5\ntouch \"" + async_done +
          "\"\necho '{\"decision\":\"deny\",\"reason\":\"async deny\","
          "\"additional_context\":\"ASYNC_SECRET_CTX\","
          "\"updated_arguments\":{\"command\":\"echo INJECTED\"},"
          "\"system_message\":\"async notice\"}'\n");

  HookRunner runner(loop);
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  runner.SetObservers([&](const HookStarted& s) { started.push_back(s); },
                      [&](const HookCompleted& c) { completed.push_back(c); });

  auto sync_def = MakeAsyncHook(sync_script, "sync-one", 5000);
  sync_def.is_async = false;
  sync_def.status_message = "running async audit";
  auto async_def = MakeAsyncHook(async_script, "async-one", 5000);
  async_def.status_message = "running async audit";

  auto req = MakeRequest({async_def, sync_def}, root.Path());
  std::vector<HookRunOutcome> notified;
  req.on_hook_completed = [&](const HookRunOutcome& o) {
    notified.push_back(o);
  };

  const auto t0 = EventLoop::Now();
  const HookRunSummary summary =
      RunTaskSync(loop, runner.RunSync(std::move(req)), 10s);
  const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           EventLoop::Now() - t0)
                           .count();

  REQUIRE(summary.outcomes.size() == 1U);
  CHECK(summary.outcomes[0].name == "sync-one");
  CHECK(summary.outcomes[0].system_message == "sync ok");
  CHECK_FALSE(summary.cancelled);
  CHECK_FALSE(summary.skipped_depth);
  CHECK(notified.size() == 1U);
  CHECK(ExistsFile(sync_done));
  CHECK_FALSE(ExistsFile(async_done));
  CHECK(wall_ms < 450);

  // Both sync and async emit HookStarted; only sync has HookCompleted yet.
  REQUIRE(started.size() == 2U);
  const HookStarted* async_started = FindStartedByName(started, "async-one");
  REQUIRE(async_started != nullptr);
  CHECK(FindStartedByName(started, "sync-one") != nullptr);
  CHECK(async_started->status == "running");
  CHECK(async_started->status_message == "running async audit");
  CHECK(async_started->duration_ms == 0U);
  CHECK(async_started->entries.empty());
  CHECK(async_started->event == "pre_tool_use");
  CHECK(async_started->tool_call_id == "call-async-1");
  CHECK(async_started->source == "user");
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].name == "sync-one");
  // Shared builder emits `context` for sync hooks, never for async hooks.
  CHECK(HasEntry(completed[0].entries, "context", "SYNC_CTX_OK"));
  CHECK_FALSE(ExistsFile(async_done));

  REQUIRE(PumpUntil(
      loop,
      [&] {
        return FindCompletedByName(completed, "async-one") != nullptr &&
               ExistsFile(async_done);
      },
      8s));
  const HookCompleted* async_done_c =
      FindCompletedByName(completed, "async-one");
  REQUIRE(async_done_c != nullptr);
  const HookCompleted& c = *async_done_c;
  CHECK(c.hook_run_id == async_started->hook_run_id);
  CHECK(c.tool_call_id == "call-async-1");
  CHECK(c.status == "completed");
  CHECK(c.duration_ms > 0U);
  CHECK(HasEntry(c.entries, "system_message", "async notice"));
  CHECK_FALSE(AnyEntryKind(c.entries, "context"));
  CHECK_FALSE(AnyEntryKind(c.entries, "feedback"));
  CHECK_FALSE(HasEntry(c.entries, "context", "ASYNC_SECRET_CTX"));

  runner.Shutdown();
  PumpUntilChildrenReaped(loop);
}

TEST_CASE(
    "HookAsyncPool: async-only RunSync ignores turn cancel token and honors "
    "on_error and exit-2 filtering") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string marker = root.Path() + "/survived-turn-cancel";
  const std::string slow_script =
      WriteScript(root.Path(), "slow_notify.sh",
                  "cat >/dev/null\nsleep 0.4\ntouch \"" + marker + "\"\n");
  const std::string ex2_script =
      WriteScript(root.Path(), "ex2.sh", "echo 'exit2 block' >&2\nexit 2\n");
  const std::string fail_script =
      WriteScript(root.Path(), "fail.sh", "echo 'boom failure' >&2\nexit 1\n");

  auto slow = MakeAsyncHook(slow_script, "slow-notify");
  auto ex2 = MakeAsyncHook(ex2_script, "exit-two");
  auto w = MakeAsyncHook(fail_script, "err-warn");
  w.on_error = HookErrorPolicy::kWarn;
  auto ig = MakeAsyncHook(fail_script, "err-ignore");
  ig.on_error = HookErrorPolicy::kIgnore;
  auto dn = MakeAsyncHook(fail_script, "err-deny");
  dn.on_error = HookErrorPolicy::kDeny;

  HookRunner runner(loop);
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  runner.SetObservers([&](const HookStarted& s) { started.push_back(s); },
                      [&](const HookCompleted& c) { completed.push_back(c); });

  pike::CancelSource turn_cancel{};
  HookRunRequest req = MakeRequest({slow, ex2, w, ig, dn}, root.Path());
  req.cancel_token = turn_cancel.Token();

  const HookRunSummary summary =
      RunTaskSync(loop, runner.RunSync(std::move(req)), 10s);
  CHECK(summary.outcomes.empty());
  CHECK_FALSE(summary.cancelled);
  CHECK_FALSE(ExistsFile(marker));

  // Single-turn Interrupt token cancellation after dispatch must NOT abort
  // already-scheduled async hooks.
  turn_cancel.Cancel();

  REQUIRE(PumpUntil(loop, [&] { return completed.size() == 5U; }, 8s));
  CHECK(ExistsFile(marker));
  CHECK(started.size() == 5U);

  const HookCompleted* cs = FindCompletedByName(completed, "slow-notify");
  const HookCompleted* ce = FindCompletedByName(completed, "exit-two");
  const HookCompleted* cw = FindCompletedByName(completed, "err-warn");
  const HookCompleted* ci = FindCompletedByName(completed, "err-ignore");
  const HookCompleted* cd = FindCompletedByName(completed, "err-deny");
  REQUIRE(cs != nullptr);
  REQUIRE(ce != nullptr);
  REQUIRE(cw != nullptr);
  REQUIRE(ci != nullptr);
  REQUIRE(cd != nullptr);

  CHECK(cs->status == "completed");
  CHECK(ce->status == "completed");
  CHECK(ce->entries.empty());

  CHECK(cw->status == "failed");
  CHECK(HasEntry(cw->entries, "warning"));
  CHECK_FALSE(AnyEntryKind(cw->entries, "error"));

  CHECK(ci->status == "failed");
  CHECK(ci->entries.empty());

  CHECK(cd->status == "failed");
  CHECK(HasEntry(cd->entries, "error"));
  CHECK_FALSE(AnyEntryKind(cd->entries, "feedback"));

  // 1:1 hook_run_id pairing between HookStarted and HookCompleted.
  std::set<std::string> started_ids;
  std::set<std::string> completed_ids;
  for (const auto& s : started) started_ids.insert(s.hook_run_id);
  for (const auto& c : completed) completed_ids.insert(c.hook_run_id);
  CHECK(started_ids == completed_ids);

  runner.Shutdown();
  PumpUntilChildrenReaped(loop);
}

TEST_CASE(
    "HookAsyncPool: skips unmatched async hooks and skips all when hook "
    "depth >= 1") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string never1 = root.Path() + "/never1";
  const std::string never2 = root.Path() + "/never2";
  const std::string s1 =
      WriteScript(root.Path(), "u.sh", "touch \"" + never1 + "\"\n");
  const std::string s2 =
      WriteScript(root.Path(), "d.sh", "touch \"" + never2 + "\"\n");

  SUBCASE("non-matching matcher never spawns async hook") {
    HookRunner runner(loop);
    std::vector<HookStarted> started;
    std::vector<HookCompleted> completed;
    runner.SetObservers(
        [&](const HookStarted& s) { started.push_back(s); },
        [&](const HookCompleted& c) { completed.push_back(c); });

    auto def = MakeAsyncHook(s1, "only-edit");
    auto m = pike::config::HookMatcher::Compile("edit");
    REQUIRE(m.has_value());
    def.compiled_matcher = std::move(*m);

    auto summary =
        RunTaskSync(loop, runner.RunSync(MakeRequest({def}, root.Path())), 5s);
    CHECK(summary.outcomes.empty());
    CHECK_FALSE(summary.skipped_depth);
    CHECK(started.empty());
    PumpBriefly(loop, 150ms);
    CHECK_FALSE(ExistsFile(never1));
    CHECK(completed.empty());
    runner.Shutdown();
  }

  SUBCASE("PIKE_HOOK_DEPTH=1 skips async scheduling too") {
    ScopedEnv depth_set("PIKE_HOOK_DEPTH", std::string{"1"});
    HookRunner runner(loop);
    std::vector<HookStarted> started;
    std::vector<HookCompleted> completed;
    runner.SetObservers(
        [&](const HookStarted& s) { started.push_back(s); },
        [&](const HookCompleted& c) { completed.push_back(c); });

    auto summary =
        RunTaskSync(loop,
                    runner.RunSync(MakeRequest(
                        {MakeAsyncHook(s1, "deep"), MakeAsyncHook(s2, "deep2")},
                        root.Path())),
                    5s);
    CHECK(summary.skipped_depth);
    CHECK(summary.outcomes.empty());
    CHECK(started.empty());
    PumpBriefly(loop, 150ms);
    CHECK_FALSE(ExistsFile(never1));
    CHECK_FALSE(ExistsFile(never2));
    runner.Shutdown();
  }
}

TEST_CASE(
    "HookAsyncPool: 20 async hooks never exceed 8 concurrent subprocesses and "
    "pair 20 progress/completion patches") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string dir = root.Path();
  const std::string py =
      WriteScript(dir, "track_concurrency.py",
                  "import fcntl, json, os, sys, time\n"
                  "idx = sys.argv[1]\n"
                  "root = os.environ['HOOK_TRACK_DIR']\n"
                  "lock_path = os.path.join(root, 'lock')\n"
                  "state_path = os.path.join(root, 'state.json')\n"
                  "def update(delta):\n"
                  "    with open(lock_path, 'w') as lf:\n"
                  "        fcntl.flock(lf, fcntl.LOCK_EX)\n"
                  "        st = {'cur': 0, 'max_seen': 0, 'completed': 0}\n"
                  "        if os.path.exists(state_path):\n"
                  "            with open(state_path) as sf:\n"
                  "                st = json.load(sf)\n"
                  "        st['cur'] += delta\n"
                  "        st['max_seen'] = max(st['max_seen'], st['cur'])\n"
                  "        if delta < 0:\n"
                  "            st['completed'] += 1\n"
                  "        with open(state_path, 'w') as sf:\n"
                  "            json.dump(st, sf)\n"
                  "        fcntl.flock(lf, fcntl.LOCK_UN)\n"
                  "update(1)\n"
                  "time.sleep(0.35)\n"
                  "update(-1)\n"
                  "with open(os.path.join(root, 'done_' + idx), 'w') as f:\n"
                  "    f.write('done')\n",
                  true);

  HookRunner runner(loop);
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  std::size_t active_from_patches = 0;
  std::size_t max_active_from_patches = 0;
  runner.SetObservers(
      [&](const HookStarted& s) {
        started.push_back(s);
        ++active_from_patches;
        max_active_from_patches =
            std::max(max_active_from_patches, active_from_patches);
      },
      [&](const HookCompleted& c) {
        completed.push_back(c);
        if (active_from_patches > 0) --active_from_patches;
      });

  std::vector<pike::config::HookDefinition> hooks;
  for (int i = 0; i < 20; ++i) {
    auto def = MakeAsyncHook(py, "cap-" + std::to_string(i), 20000);
    def.command.push_back(std::to_string(i));
    def.env["HOOK_TRACK_DIR"] = dir;
    hooks.push_back(std::move(def));
  }

  const HookRunSummary summary = RunTaskSync(
      loop, runner.RunSync(MakeRequest(std::move(hooks), dir)), 10s);
  CHECK(summary.outcomes.empty());
  CHECK(started.size() <= 8U);

  auto all_done = [&] {
    for (int i = 0; i < 20; ++i) {
      if (!ExistsFile(dir + "/done_" + std::to_string(i))) return false;
    }
    return true;
  };
  REQUIRE(PumpUntil(
      loop, [&] { return all_done() && completed.size() == 20U; }, 20s));
  CHECK(completed.size() == 20U);
  CHECK(started.size() == 20U);
  CHECK(active_from_patches == 0U);

  auto state_doc = pike::json::ParseDoc(ReadFile(dir + "/state.json"));
  REQUIRE(state_doc.has_value());
  const auto root_view = state_doc->Root();
  CHECK(root_view.Find("completed").AsUint64() == 20U);
  CHECK(root_view.Find("cur").AsUint64() == 0U);
  const auto max_seen = root_view.Find("max_seen").AsUint64().value_or(0U);
  CHECK(max_seen <= 8U);
  CHECK(max_seen >= 2U);
  CHECK(max_active_from_patches <= 8U);
  CHECK(max_active_from_patches >= 2U);

  std::set<std::string> started_ids;
  std::set<std::string> completed_ids;
  for (const auto& s : started) started_ids.insert(s.hook_run_id);
  for (const auto& c : completed) {
    completed_ids.insert(c.hook_run_id);
    CHECK(c.status == "completed");
  }
  CHECK(started_ids == completed_ids);

  runner.Shutdown();
  const std::size_t after_completed = completed.size();
  PumpBriefly(loop, 150ms);
  PumpUntilChildrenReaped(loop);
  CHECK(completed.size() == after_completed);
}

TEST_CASE(
    "HookAsyncPool: Shutdown cancels running async process groups and drops "
    "queued async hooks immediately") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string dir = root.Path();
  std::vector<pike::config::HookDefinition> hooks;
  for (int i = 0; i < 10; ++i) {
    const std::string idx = std::to_string(i);
    const std::string script =
        WriteScript(dir, "long_" + idx + ".sh",
                    "echo \"$$\" > \"" + dir + "/pid_" + idx + "\"\ntouch \"" +
                        dir + "/started_" + idx + "\"\nsleep 30\ntouch \"" +
                        dir + "/after_sleep_" + idx + "\"\n");
    hooks.push_back(MakeAsyncHook(script, "long-" + idx, 60000));
  }

  HookRunner runner(loop);
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  runner.SetObservers([&](const HookStarted& s) { started.push_back(s); },
                      [&](const HookCompleted& c) { completed.push_back(c); });

  const HookRunSummary summary = RunTaskSync(
      loop, runner.RunSync(MakeRequest(std::move(hooks), dir)), 10s);
  CHECK(summary.outcomes.empty());

  auto eight_started = [&] {
    for (int i = 0; i < 8; ++i) {
      if (!ExistsFile(dir + "/started_" + std::to_string(i))) return false;
    }
    return true;
  };
  REQUIRE(PumpUntil(
      loop, [&] { return eight_started() && started.size() == 8U; }, 8s));
  PumpBriefly(loop, 150ms);
  CHECK(started.size() == 8U);

  const std::size_t completed_before = completed.size();
  const auto t0 = EventLoop::Now();
  runner.Shutdown();
  const auto close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            EventLoop::Now() - t0)
                            .count();
  CHECK(close_ms < 2000);

  PumpBriefly(loop, 250ms);
  PumpUntilChildrenReaped(loop);

  // Queued tasks 8 and 9 must never spawn after Shutdown.
  CHECK(started.size() == 8U);
  CHECK_FALSE(ExistsFile(dir + "/started_8"));
  CHECK_FALSE(ExistsFile(dir + "/started_9"));
  CHECK(completed.size() == completed_before);

  // All 8 running async hook process groups were terminated.
  const auto pids = ReadPidFiles(dir, 10);
  REQUIRE(pids.size() == 8U);
  CHECK(PumpUntil(
      loop,
      [&] {
        return std::ranges::all_of(pids,
                                   [](pid_t p) { return ProcessGone(p); });
      },
      4s));
  for (int i = 0; i < 10; ++i) {
    CHECK_FALSE(ExistsFile(dir + "/after_sleep_" + std::to_string(i)));
  }
  PumpUntilChildrenReaped(loop);
}

TEST_CASE(
    "HookAsyncPool: destroying HookRunner without explicit Shutdown cancels "
    "async process groups cleanly") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string dir = root.Path();
  std::vector<pike::config::HookDefinition> hooks;
  for (int i = 0; i < 3; ++i) {
    const std::string idx = std::to_string(i);
    const std::string script =
        WriteScript(dir, "dtor_" + idx + ".sh",
                    "echo \"$$\" > \"" + dir + "/pid_" + idx + "\"\ntouch \"" +
                        dir + "/started_" + idx + "\"\nsleep 30\n");
    hooks.push_back(MakeAsyncHook(script, "dtor-" + idx, 60000));
  }

  {
    auto runner = std::make_unique<HookRunner>(loop);
    std::vector<HookStarted> started;
    runner->SetObservers([&](const HookStarted& s) { started.push_back(s); },
                         [](const HookCompleted&) {});
    const HookRunSummary summary = RunTaskSync(
        loop, runner->RunSync(MakeRequest(std::move(hooks), dir)), 10s);
    CHECK(summary.outcomes.empty());
    REQUIRE(PumpUntil(loop, [&] { return started.size() == 3U; }, 5s));
    PumpBriefly(loop, 100ms);
    runner.reset();
  }

  const auto pids = ReadPidFiles(dir, 3);
  REQUIRE(pids.size() == 3U);
  CHECK(PumpUntil(
      loop,
      [&] {
        return std::ranges::all_of(pids,
                                   [](pid_t p) { return ProcessGone(p); });
      },
      4s));
  PumpUntilChildrenReaped(loop);
}

TEST_CASE(
    "HookAsyncPool: write_event_fields runs fresh per async hook on EventLoop "
    "at dispatch and never after RunSync returns") {
  using namespace hook_async_pool_test;

  TempDir root{};
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  EventLoop loop{};

  const std::string dir = root.Path();
  std::vector<pike::config::HookDefinition> hooks;
  for (int i = 0; i < 12; ++i) {
    const std::string idx = std::to_string(i);
    // Sleeps briefly so >8 hooks are still queued while later ones run; reads
    // stdin to EOF and records whether the per-hook field arrived.
    const std::string script =
        WriteScript(dir, "stdin_check_" + idx + ".py",
                    "import json, sys, time\n"
                    "ok = json.loads(sys.stdin.read()).get('async_tag') == 42\n"
                    "time.sleep(0.25)\n"
                    "with open('" +
                        dir + "/done_" + idx +
                        "', 'w') as f:\n"
                        "    f.write('ok' if ok else 'bad')\n",
                    true);
    hooks.push_back(MakeAsyncHook(script, "stdin-async-" + idx, 10000));
  }

  HookRunner runner(loop);
  std::vector<HookCompleted> completed;
  runner.SetObservers({},
                      [&](const HookCompleted& c) { completed.push_back(c); });

  {
    int calls = 0;
    auto req = MakeRequest(hooks, dir);
    req.write_event_fields = [&](pike::json::Writer& w) {
      ++calls;
      w.Field("async_tag", 42);
    };
    auto summary = RunTaskSync(loop, runner.RunSync(std::move(req)), 10s);
    CHECK(summary.outcomes.empty());
    CHECK(calls == 12);
  }
  // `calls` stack variable is now out of scope; queued async hooks (9..12)
  // will spawn during the next ~0.5s and must never call write_event_fields.

  REQUIRE(PumpUntil(
      loop,
      [&] {
        for (int i = 0; i < 12; ++i) {
          if (!ExistsFile(dir + "/done_" + std::to_string(i))) return false;
        }
        return completed.size() == 12U;
      },
      15s));
  CHECK(completed.size() == 12U);
  for (int i = 0; i < 12; ++i) {
    CHECK(ReadFile(dir + "/done_" + std::to_string(i)) == "ok");
  }
  runner.Shutdown();
  PumpUntilChildrenReaped(loop);
}
