#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "MockProviderEnvironment.hpp"
#include "ProcTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_life_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::session::HookCompleted;
using pike::session::HookStarted;
using pike::session::ProjectTrustAction;
using pike::session::ReadModelBase;
using pike::session::ReloadResources;
using pike::session::ResourcesReloaded;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SetProjectTrust;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::ToolPipeline;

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

std::string MakeHookJson(std::string_view name, const std::string& script,
                         std::string_view matcher,
                         std::string_view on_error = {},
                         std::optional<std::uint64_t> timeout_ms = {},
                         std::string_view status_message = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  if (!matcher.empty()) w.Field("matcher", std::string{matcher});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (on_error.size() > 0U) w.Field("on_error", std::string{on_error});
  if (timeout_ms.has_value()) w.Field("timeout_ms", *timeout_ms);
  if (status_message.size() > 0U) {
    w.Field("status_message", std::string{status_message});
  }
  w.EndObject();
  return w.Finish();
}

std::string PreToolHooksBody(const std::vector<std::string>& defs) {
  std::string out = "{\"hooks\":{\"pre_tool_use\":[";
  for (std::size_t i = 0; i < defs.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(defs[i]);
  }
  out.append("]}}");
  return out;
}

const ToolExecutionRecord* ToolRec(const ReadModelBase& snap,
                                   std::string_view id) {
  const auto* r = FindToolRecord(snap, id);
  if (r == nullptr) FAIL("missing tool record");
  return r;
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

struct SessionRig {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<pike::ai::ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  SessionRig() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  void WriteUserHooks(const std::vector<std::string>& defs) {
    WriteFileWithParents(cdir + "/hooks.json", PreToolHooksBody(defs));
  }

  void Open(pike::ai::MockScript script,
            pike::config::ResourceLoaderOptions ro_in = {},
            bool no_hooks_cfg = false) {
    pike::config::ResourceLoaderOptions ro = std::move(ro_in);
    ro.cwd = ws;
    if (ro.config_dir.empty()) ro.config_dir = cdir;
    if (!ro.project_trust_override.has_value()) {
      ro.project_trust_override = true;
    }
    auto pc = std::make_unique<ToolPipeline::Config>();
    pc->workspace_root = ws;
    pipe = std::make_unique<ToolPipeline>(loop, std::move(*pc));
    models = std::make_unique<pike::ai::ModelRuntime>(
        pike::ai::ModelRuntime::CreateMock(std::move(script)));

    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::FullAccess();
    cfg.allow_interactions = true;
    cfg.resources = ro;
    cfg.no_hooks = no_hooks_cfg;

    auto spec = pike::session::SessionOpenSpec::InMemory("hook-life");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() { return *coord; }

  bool RunPrompt(std::string_view text = "go") {
    if (coord == nullptr) return false;
    if (!coord->Submit(SubmitPrompt{.prompt = std::string{text}}).has_value()) {
      return false;
    }
    return PumpUntil(loop, [&] { return coord->turn_settled(); }, 30s);
  }
};

std::vector<pike::session::SessionGenesisRecord> GenesisOf(
    const ReadModelBase& snap) {
  std::vector<pike::session::SessionGenesisRecord> out;
  for (const auto& e : snap.records) {
    if (e.record && std::holds_alternative<pike::session::SessionGenesisRecord>(
                        *e.record)) {
      out.push_back(std::get<pike::session::SessionGenesisRecord>(*e.record));
    }
  }
  return out;
}

}  // namespace hook_life_test

TEST_CASE(
    "HookLifecycle: session on_error, exit 2, 1 MiB cap, and user-only "
    "system_message") {
  using namespace hook_life_test;

  SUBCASE(
      "exit 0 blank pass runs tool; omitted on_error defaults to warn on "
      "invalid JSON and emits warning entry") {
    SessionRig rig;
    auto pass_s = WriteScript(rig.root.Path(), "p.sh", "cat >/dev/null\n");
    auto bad_s = WriteScript(rig.root.Path(), "bad.sh", "echo not-json\n");
    rig.WriteUserHooks({MakeHookJson("blank-pass", pass_s, ""),
                        MakeHookJson("default-warn", bad_s, "bash")});

    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo hook-warn-ok")}),
                  pike::test::TextTurn("done")},
    });
    std::vector<HookCompleted> completed;
    auto sub = pike::test::OnPatch<HookCompleted>(
        rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
    StreamRecorder rec{rig.C()};
    REQUIRE(rig.RunPrompt());

    const auto* r = ToolRec(rig.C().Snapshot(), "b1");
    if (r != nullptr) CHECK(r->success);
    REQUIRE(completed.size() == 2U);
    CHECK(completed[0].status == "completed");
    CHECK(completed[1].status == "failed");
    bool saw_warning = false;
    for (const auto& e : completed[1].entries) {
      if (e.kind == "warning") saw_warning = true;
    }
    CHECK(saw_warning);
    VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());
  }

  SUBCASE("on_error ignore continues silently and on_error deny blocks") {
    {
      SessionRig rig;
      auto bad_s = WriteScript(rig.root.Path(), "bad.sh", "exit 9\n");
      rig.WriteUserHooks({MakeHookJson("ig", bad_s, "bash", "ignore")});
      rig.Open({
          .turns = {pike::test::ToolTurn({BashCall("b1", "echo ignored-ok")}),
                    pike::test::TextTurn("done")},
      });
      std::vector<HookCompleted> completed;
      auto sub = pike::test::OnPatch<HookCompleted>(
          rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
      REQUIRE(rig.RunPrompt());
      const auto* r = ToolRec(rig.C().Snapshot(), "b1");
      if (r != nullptr) CHECK(r->success);
      REQUIRE(completed.size() == 1U);
      CHECK(completed[0].status == "failed");
      CHECK(completed[0].entries.empty());
    }
    {
      SessionRig rig;
      auto bad_s = WriteScript(rig.root.Path(), "bad.sh", "exit 1\n");
      rig.WriteUserHooks({MakeHookJson("dn", bad_s, "bash", "deny")});
      const std::string out = rig.ws + "/denied-file.txt";
      rig.Open({
          .turns = {pike::test::ToolTurn({BashCall("b1", "touch " + out)}),
                    pike::test::TextTurn("done")},
      });
      std::vector<HookCompleted> completed;
      auto sub = pike::test::OnPatch<HookCompleted>(
          rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
      REQUIRE(rig.RunPrompt());
      CHECK_FALSE(ExistsFile(out));
      const auto* r = ToolRec(rig.C().Snapshot(), "b1");
      if (r != nullptr) {
        CHECK_FALSE(r->success);
        CHECK(r->error_code == "PermissionDenied");
      }
      REQUIRE(completed.size() == 1U);
      CHECK(completed[0].status == "failed");
      bool saw_error_entry = false;
      for (const auto& e : completed[0].entries) {
        if (e.kind == "error") saw_error_entry = true;
      }
      CHECK(saw_error_entry);
    }
  }

  SUBCASE(
      "exit 2 stderr denies with stderr reason; exit 2 blank stderr is "
      "hook_error warn") {
    {
      SessionRig rig;
      auto ex2 = WriteScript(rig.root.Path(), "ex2.sh",
                             "echo 'shorthand guard block' >&2\nexit 2\n");
      rig.WriteUserHooks({MakeHookJson("ex2", ex2, "bash")});
      const std::string out = rig.ws + "/never.txt";
      rig.Open({
          .turns = {pike::test::ToolTurn({BashCall("b1", "touch " + out)}),
                    pike::test::TextTurn("done")},
      });
      std::vector<HookCompleted> completed;
      auto sub = pike::test::OnPatch<HookCompleted>(
          rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
      REQUIRE(rig.RunPrompt());
      CHECK_FALSE(ExistsFile(out));
      const auto* r = ToolRec(rig.C().Snapshot(), "b1");
      if (r != nullptr) {
        CHECK_FALSE(r->success);
        CHECK(r->content.find("shorthand guard block") != std::string::npos);
      }
      REQUIRE(completed.size() == 1U);
      CHECK(completed[0].status == "blocked");
    }
    {
      SessionRig rig;
      auto ex2b = WriteScript(rig.root.Path(), "ex2b.sh", "exit 2\n");
      rig.WriteUserHooks({MakeHookJson("ex2b", ex2b, "bash")});
      rig.Open({
          .turns = {pike::test::ToolTurn({BashCall("b1", "echo still-runs")}),
                    pike::test::TextTurn("done")},
      });
      REQUIRE(rig.RunPrompt());
      const auto* r = ToolRec(rig.C().Snapshot(), "b1");
      if (r != nullptr) CHECK(r->success);
    }
  }

  SUBCASE(">1 MiB stdout is hook_error (deny blocks, never truncates JSON)") {
    SessionRig rig;
    auto big =
        WriteScript(rig.root.Path(), "big.py",
                    "import sys\nsys.stdout.write('{\"decision\":\"pass\"}')\n"
                    "sys.stdout.write(' ' * (1024*1024))\n",
                    true);
    rig.WriteUserHooks({MakeHookJson("big", big, "bash", "deny")});
    const std::string out = rig.ws + "/big-blocked.txt";
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "touch " + out)}),
                  pike::test::TextTurn("done")},
    });
    REQUIRE(rig.RunPrompt());
    CHECK_FALSE(ExistsFile(out));
  }

  SUBCASE(
      "system_message projects only into HookCompleted entries and never "
      "into model context or tool result") {
    SessionRig rig;
    const std::string secret_text = "USER_ONLY_SYSMSG_7f3a91";
    auto sys_s = WriteScript(
        rig.root.Path(), "sysmsg.py",
        "import json\nprint(json.dumps({'decision':'pass','reason':'ok',"
        "'system_message':'" +
            secret_text + "'}))\n",
        true);
    rig.WriteUserHooks(
        {MakeHookJson("sysmsg", sys_s, "bash", {}, {}, "sys-checking")});
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo model-visible")}),
                  pike::test::TextTurn("done")},
    });
    std::vector<HookStarted> started;
    std::vector<HookCompleted> completed;
    auto s1 = pike::test::OnPatch<HookStarted>(
        rig.C(), [&](const HookStarted& s) { started.push_back(s); });
    auto s2 = pike::test::OnPatch<HookCompleted>(
        rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
    REQUIRE(rig.RunPrompt());

    REQUIRE(started.size() == 1U);
    REQUIRE(completed.size() == 1U);
    CHECK(started[0].hook_run_id == completed[0].hook_run_id);
    CHECK(started[0].status == "running");
    CHECK(completed[0].status == "completed");
    CHECK(started[0].status_message == "sys-checking");
    bool found_sys = false;
    for (const auto& e : completed[0].entries) {
      if (e.kind == "system_message" && e.text == secret_text) found_sys = true;
    }
    CHECK(found_sys);

    const auto* rec = ToolRec(rig.C().Snapshot(), "b1");
    if (rec != nullptr) {
      CHECK(rec->success);
      CHECK(rec->content.find(secret_text) == std::string::npos);
      CHECK(rec->error_message.find(secret_text) == std::string::npos);
    }
    for (const auto& req : rig.models->Inference().RecordedRequests()) {
      CHECK(req.system.find(secret_text) == std::string::npos);
      CHECK(req.system_suffix.find(secret_text) == std::string::npos);
      for (const auto& m : req.messages) {
        CHECK(m.content.find(secret_text) == std::string::npos);
      }
    }
  }

  SUBCASE(
      "no hooks configured emits zero hook patches and no_hooks disables "
      "configured hooks") {
    {
      SessionRig rig;
      rig.Open({
          .turns = {pike::test::ToolTurn({BashCall("b1", "echo clean")}),
                    pike::test::TextTurn("done")},
      });
      StreamRecorder rec{rig.C()};
      REQUIRE(rig.RunPrompt());
      CHECK(CountPatches<HookStarted>(rec.Captured().patches) == 0U);
      CHECK(CountPatches<HookCompleted>(rec.Captured().patches) == 0U);
    }
    {
      SessionRig rig;
      const std::string marker = rig.root.Path() + "/no_hooks_mark";
      auto s =
          WriteScript(rig.root.Path(), "nh.sh", "touch \"" + marker + "\"\n");
      rig.WriteUserHooks({MakeHookJson("nh", s, "bash")});
      rig.Open(
          {
              .turns = {pike::test::ToolTurn({BashCall("b1", "echo nh")}),
                        pike::test::TextTurn("done")},
          },
          pike::config::ResourceLoaderOptions{}, true);
      StreamRecorder rec{rig.C()};
      REQUIRE(rig.RunPrompt());
      CHECK_FALSE(ExistsFile(marker));
      CHECK(CountPatches<HookStarted>(rec.Captured().patches) == 0U);
      CHECK(CountPatches<HookCompleted>(rec.Captured().patches) == 0U);
    }
  }

  SUBCASE("PIKE_HOOK_DEPTH=1 in environment skips hooks in-process") {
    pike::test::ScopedEnv depth{"PIKE_HOOK_DEPTH", "1"};
    SessionRig rig;
    const std::string marker = rig.root.Path() + "/inproc_depth_mark";
    auto s =
        WriteScript(rig.root.Path(), "d.sh",
                    "touch \"" + marker +
                        "\"\n"
                        "echo '{\"decision\":\"deny\",\"reason\":\"no\"}'\n");
    rig.WriteUserHooks({MakeHookJson("depth-skip", s, "bash")});
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo depth-ok")}),
                  pike::test::TextTurn("done")},
    });
    StreamRecorder rec{rig.C()};
    REQUIRE(rig.RunPrompt());
    CHECK_FALSE(ExistsFile(marker));
    CHECK(CountPatches<HookStarted>(rec.Captured().patches) == 0U);
    const auto* r = ToolRec(rig.C().Snapshot(), "b1");
    if (r != nullptr) CHECK(r->success);
  }

  SUBCASE("PCRE2 metacharacter matcher works and regex matcher is three-tier") {
    SessionRig rig;
    const std::string marker = rig.root.Path() + "/regex_matcher";
    auto s = WriteScript(rig.root.Path(), "rx.sh",
                         "touch \"" + marker + "\"\nexit 0\n");
    rig.WriteUserHooks({MakeHookJson("rx", s, "^(bash|read)$")});
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo rx")}),
                  pike::test::TextTurn("done")},
    });
    REQUIRE(rig.RunPrompt());
    CHECK(ExistsFile(marker));
  }
}

TEST_CASE(
    "HookLifecycle: timeout and Interrupt kill process groups at session "
    "seam") {
  using namespace hook_life_test;

  SUBCASE(
      "timeout under default on_error warn lets tool run and reaps "
      "SIGTERM-ignoring grandchild") {
    SessionRig rig;
    const std::string gc_pid_file = rig.root.Path() + "/gc.pid";
    const std::string script = WriteScript(rig.root.Path(), "slow_timeout.sh",
                                           "trap '' TERM\n"
                                           "( trap '' TERM; sleep 30 ) &\n"
                                           "echo \"$!\" > \"" +
                                               gc_pid_file +
                                               "\"\n"
                                               "sleep 30\n");
    rig.WriteUserHooks({MakeHookJson("slow-timeout", script, "bash", {}, 250)});

    const auto t0 = EventLoop::Now();
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo after-timeout")}),
                  pike::test::TextTurn("recovered")},
    });
    std::vector<HookCompleted> completed;
    auto sub = pike::test::OnPatch<HookCompleted>(
        rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
    StreamRecorder rec{rig.C()};
    REQUIRE(rig.RunPrompt());
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    CHECK(elapsed_ms < 8000);
    CHECK(rig.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    const auto* r = ToolRec(rig.C().Snapshot(), "b1");
    if (r != nullptr) CHECK(r->success);
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].status == "failed");
    CHECK(PumpUntil(
        rig.loop,
        [&] {
          auto pid = ReadPidFile(gc_pid_file);
          return pid.has_value() && ProcessGone(*pid);
        },
        4s));
    VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());
  }

  SUBCASE(
      "Interrupt during slow pre_tool_use hook aborts run, kills hook "
      "group, and never runs tool") {
    SessionRig rig;
    const std::string ready_file = rig.root.Path() + "/hook-ready";
    const std::string pid_file = rig.root.Path() + "/hook-leader.pid";
    const std::string gc_file = rig.root.Path() + "/hook-gc.pid";
    const std::string script = WriteScript(rig.root.Path(), "slow_interrupt.sh",
                                           "trap '' TERM\n"
                                           "( trap '' TERM; sleep 30 ) &\n"
                                           "echo \"$!\" > \"" +
                                               gc_file +
                                               "\"\n"
                                               "echo \"$$\" > \"" +
                                               pid_file +
                                               "\"\n"
                                               "touch \"" +
                                               ready_file +
                                               "\"\n"
                                               "sleep 30\n");
    rig.WriteUserHooks({MakeHookJson("slow-int", script, "bash", {}, 30000)});

    const std::string never_file = rig.ws + "/never-ran.txt";
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "touch " + never_file)}),
                  pike::test::TextTurn("should not be called")},
    });
    std::vector<HookStarted> started;
    auto sub = pike::test::OnPatch<HookStarted>(
        rig.C(), [&](const HookStarted& s) { started.push_back(s); });
    StreamRecorder rec{rig.C()};

    REQUIRE(
        rig.C().Submit(SubmitPrompt{.prompt = "start slow hook"}).has_value());
    REQUIRE(PumpUntil(
        rig.loop, [&] { return ExistsFile(ready_file) && !started.empty(); },
        5s));

    const auto t0 = EventLoop::Now();
    REQUIRE(rig.C().Submit(pike::session::InterruptRun{}).has_value());
    REQUIRE(PumpUntil(rig.loop, [&] { return rig.C().turn_settled(); }, 8s));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    CHECK(elapsed_ms < 6000);
    CHECK(rig.C().Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK_FALSE(ExistsFile(never_file));

    const auto hp = ReadPidFile(pid_file);
    const auto gp = ReadPidFile(gc_file);
    REQUIRE(hp.has_value());
    REQUIRE(gp.has_value());
    CHECK(PumpUntil(
        rig.loop, [&] { return ProcessGone(*hp) && ProcessGone(*gp); }, 4s));
    CHECK_FALSE(rig.models->Inference().RecordedRequests().size() >= 2U);
    VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());
  }

  SUBCASE("destroying session mid-hook cancels hook subprocess cleanly") {
    SessionRig rig;
    const std::string ready_file = rig.root.Path() + "/close-ready";
    const std::string pid_file = rig.root.Path() + "/close-pid";
    const std::string script = WriteScript(rig.root.Path(), "close_hook.sh",
                                           "echo \"$$\" > \"" + pid_file +
                                               "\"\n"
                                               "touch \"" +
                                               ready_file +
                                               "\"\n"
                                               "sleep 30\n");
    rig.WriteUserHooks(
        {MakeHookJson("close-guard", script, "bash", {}, 30000)});
    rig.Open({
        .turns = {pike::test::ToolTurn({BashCall("b1", "echo hi")}),
                  pike::test::TextTurn("done")},
    });
    REQUIRE(rig.coord->Submit(SubmitPrompt{.prompt = "run"}).has_value());
    REQUIRE(PumpUntil(rig.loop, [&] { return ExistsFile(ready_file); }, 5s));
    const auto hp = ReadPidFile(pid_file);
    REQUIRE(hp.has_value());

    rig.coord.reset();  // closes SessionCoordinator while hook is running
    rig.pipe.reset();
    rig.models.reset();
    PumpUntilChildrenReaped(rig.loop);
    CHECK(PumpUntil(rig.loop, [&] { return ProcessGone(*hp); }, 4s));
  }
}

TEST_CASE("HookLifecycle: SessionSpec.shell_env never leaks into hooks") {
  using namespace hook_life_test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  const std::string prepend_dir = dir.Path() + "/custom-bash-bin";
  const std::string dump_file = dir.Path() + "/hook-env.json";
  CreateDirectories(ws);
  CreateDirectories(prepend_dir);

  const std::string hook_py =
      WriteScript(dir.Path(), "env_probe.py",
                  "import json, os\n"
                  "env = dict(os.environ)\n"
                  "out = {\n"
                  "  'leak_probe': env.get('HOOK_LEAK_PROBE'),\n"
                  "  'path_has_prepend': '" +
                      prepend_dir +
                      "' in env.get('PATH', '')\n"
                      "}\n"
                      "with open(os.environ['DUMP_JSON'], 'w') as f:\n"
                      "    json.dump(out, f)\n"
                      "print('{}')\n",
                  true);
  pike::json::Writer hw;
  hw.BeginObject();
  hw.Field("name", "env-probe");
  hw.Field("matcher", "bash");
  hw.BeginArray("command");
  hw.Elem(hook_py);
  hw.EndArray();
  hw.BeginObject("env");
  hw.Field("DUMP_JSON", dump_file);
  hw.EndObject();
  hw.EndObject();
  WriteFileWithParents(agent + "/hooks.json", PreToolHooksBody({hw.Finish()}));

  const std::string sse0 = sse::BashTurn(
      "b_env", R"({"command":"printf '%s' \"$HOOK_LEAK_PROBE\""})");
  const std::string sse1 = sse::ChatTurn("done shell env check");
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", sse0);
  WriteFile(sse_dir + "/turn-1.sse", sse1);

  MockProviderEnvironment mock_env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  pike::frontend::SessionChannel::Options opts{};
  opts.spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.spec.cwd = ws;
  opts.spec.config_dir = agent;
  opts.spec.no_mcp = true;
  opts.spec.shell_env.env_overrides = {
      {"HOOK_LEAK_PROBE", "shell-env-secret-xyz"}};
  opts.spec.shell_env.path_prepend = {prepend_dir};

  auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
  REQUIRE(ch_res.has_value());
  if (!ch_res.has_value()) return;
  auto ch = std::move(*ch_res);

  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch,
                              SubmitPrompt{.prompt = "run shell env probe"})
              .has_value());
  const auto* rec = ToolRec(ch->Snapshot(), "b_env");
  if (rec != nullptr) {
    CHECK(rec->success);
    CHECK(rec->content.find("shell-env-secret-xyz") != std::string::npos);
  }

  auto dump = pike::json::ParseDoc(ReadFileOrEmpty(dump_file));
  REQUIRE(dump.has_value());
  if (!dump.has_value()) return;
  const auto root = dump->Root();
  CHECK(root.Find("leak_probe").IsNull());
  CHECK(root.GetBool("path_has_prepend") == std::optional<bool>{false});
}

TEST_CASE(
    "HookLifecycle: RunPike child env strips provider secrets and "
    "PIKE_HOOK_DEPTH skips hooks") {
  using namespace hook_life_test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws", cfg = dir.Path() + "/cfg";
  const std::string sse_dir = dir.Path() + "/sse", home = dir.Path() + "/home";
  CreateDirectories(ws);
  CreateDirectories(cfg);
  CreateDirectories(home);

  WriteFileWithParents(
      cfg + "/config.json",
      R"({"providers":{"customprov":{"api_key_env":"CUSTOM_PROVIDER_BEARER"}}})");

  const std::string env_dump_path = dir.Path() + "/child-hook-env.json";
  const std::string env_script =
      WriteScript(dir.Path(), "dump_child_env.py",
                  "import json, os\n"
                  "with open(os.environ['ENV_DUMP_OUT'], 'w') as f:\n"
                  "    json.dump(dict(os.environ), f)\n"
                  "print('{}')\n",
                  true);
  pike::json::Writer hw;
  hw.BeginObject();
  hw.Field("name", "child-env-dump");
  hw.Field("matcher", "bash");
  hw.BeginArray("command");
  hw.Elem(env_script);
  hw.EndArray();
  hw.BeginObject("env");
  hw.Field("ENV_DUMP_OUT", env_dump_path);
  hw.Field("HOOK_OVERLAY_VAR", "hook-overlay-ok");
  hw.EndObject();
  hw.EndObject();
  WriteFileWithParents(cfg + "/hooks.json", PreToolHooksBody({hw.Finish()}));

  CreateDirectories(sse_dir);
  sse::WriteTurns(
      sse_dir,
      std::vector<std::string>{
          sse::BashTurn("b_child", R"({"command":"echo child-bash-ran"})"),
          sse::ChatTurn("child run finished")});

  const std::vector<std::string> base_env = {
      "PATH=/usr/bin:/bin",
      "HOME=" + home,
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_CONFIG_DIR=" + cfg,
      "PIKE_SESSION_DIR=" + dir.Path() + "/sessions",
      "PIKE_STATE_DIR=" + dir.Path() + "/state",
      "OPENAI_API_KEY=sk-should-not-leak-123",
      "ANTHROPIC_API_KEY=sk-ant-leak-456",
      "GEMINI_API_KEY={{SECRET_iml6xgfo}}",
      "MY_PROVIDER_API_KEY={{SECRET_jw6n4qms}}",
      "CUSTOM_PROVIDER_BEARER={{SECRET_i5urc5fa}}",
  };

  {
    const auto r =
        RunPike({"-p", "--no-mcp", "run the bash tool"}, base_env, ws);
    CAPTURE(r.stderr_text);
    CAPTURE(r.stdout_text);
    REQUIRE(r.exit_code == 0);
    CHECK(r.stdout_text.find("child run finished") != std::string::npos);

    auto doc = pike::json::ParseDoc(ReadFileOrEmpty(env_dump_path));
    REQUIRE(doc.has_value());
    if (!doc.has_value()) return;
    const auto env = doc->Root();
    CHECK(env.GetString("PIKE_EVENT") ==
          std::optional<std::string_view>{"pre_tool_use"});
    CHECK(env.GetString("PIKE_HOOK_SOURCE") ==
          std::optional<std::string_view>{"user"});
    CHECK(env.GetString("PIKE_HOOK_DEPTH") ==
          std::optional<std::string_view>{"1"});
    CHECK(env.GetString("PIKE_TOOL_NAME") ==
          std::optional<std::string_view>{"bash"});
    CHECK(env.GetString("HOOK_OVERLAY_VAR") ==
          std::optional<std::string_view>{"hook-overlay-ok"});
    CHECK(env.GetString("PIKE_SESSION_ID").value_or("").size() > 0U);
    CHECK(env.GetString("PIKE_TURN_ID").value_or("").size() > 0U);
    std::error_code canon_ec;
    const auto canon_ws = std::filesystem::canonical(ws, canon_ec);
    REQUIRE(!canon_ec);
    CHECK(env.GetString("PIKE_CWD").value_or("") == canon_ws.string());
    CHECK(!env.Find("OPENAI_API_KEY"));
    CHECK(!env.Find("ANTHROPIC_API_KEY"));
    CHECK(!env.Find("GEMINI_API_KEY"));
    CHECK(!env.Find("MY_PROVIDER_API_KEY"));
    CHECK(!env.Find("CUSTOM_PROVIDER_BEARER"));
    CHECK(!env.GetString("PATH").value_or("").empty());
  }

  SUBCASE("PIKE_HOOK_DEPTH=1 on nested pike skips hook execution entirely") {
    const std::string depth_marker = dir.Path() + "/depth1-hook-marker";
    const std::string deny_script =
        WriteScript(dir.Path(), "deny_marker.sh",
                    "touch \"" + depth_marker +
                        "\"\n"
                        "echo 'should never run' >&2\nexit 2\n");
    WriteFileWithParents(
        cfg + "/hooks.json",
        PreToolHooksBody({MakeHookJson("depth-deny", deny_script, "bash")}));

    for (const std::string& depth_val : {std::string{"1"}, std::string{"3"}}) {
      std::vector<std::string> env_with_depth = base_env;
      env_with_depth.push_back("PIKE_HOOK_DEPTH=" + depth_val);
      const auto r =
          RunPike({"-p", "--no-mcp", "run the bash tool"}, env_with_depth, ws);
      CAPTURE(depth_val);
      CAPTURE(r.stderr_text);
      REQUIRE(r.exit_code == 0);
      CHECK(r.stdout_text.find("child run finished") != std::string::npos);
      CHECK_FALSE(ExistsFile(depth_marker));
    }
  }
}

TEST_CASE(
    "HookLifecycle: SessionChannel live /reload and set_project_trust "
    "update hooks without Session Genesis mutation") {
  using namespace hook_life_test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  CreateDirectories(ws);
  CreateDirectories(sse_dir);

  sse::WriteTurns(
      sse_dir,
      std::vector<std::string>{
          // Turn 0-1: initial prompt bash + text.
          sse::BashTurn("b0", R"({"command":"echo b0"})"),
          sse::ChatTurn("r0"),
          // Turn 2-3: after reload adds deny hook -> bash denied + text.
          sse::BashTurn("b1", R"({"command":"echo b1"})"),
          sse::ChatTurn("r1"),
          // Turn 4-5: after reload removes hook -> bash runs + text.
          sse::BashTurn("b2", R"({"command":"echo b2"})"),
          sse::ChatTurn("r2"),
          // Turn 6-7: before project trust -> project hook ignored, bash runs.
          sse::BashTurn("b3", R"({"command":"echo b3"})"),
          sse::ChatTurn("r3"),
          // Turn 8-9: after project trust granted -> project hook denies bash.
          sse::BashTurn("b4", R"({"command":"echo b4"})"),
          sse::ChatTurn("r4"),
          // Turn 10-11: after project untrusted -> project hook skipped.
          sse::BashTurn("b5", R"({"command":"echo b5"})"),
          sse::ChatTurn("r5"),
      });

  MockProviderEnvironment mock_env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  pike::frontend::SessionChannel::Options opts{};
  opts.spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.spec.cwd = ws;
  opts.spec.config_dir = agent;
  opts.spec.no_mcp = true;

  // Ensure undecided trust in isolated store (no saved trust file ->
  // untrusted).
  WriteFileWithParents(
      ws + "/.pike/hooks.json",
      PreToolHooksBody(
          {MakeHookJson("proj-guard",
                        WriteScript(dir.Path(), "proj_hook.sh",
                                    "touch \"" + dir.Path() +
                                        "/proj-hook-marker\"\n"
                                        "echo '{\"decision\":\"deny\","
                                        "\"reason\":\"project blocked\"}'\n"),
                        "bash")}));
  const std::string proj_marker = dir.Path() + "/proj-hook-marker";

  auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
  REQUIRE(ch_res.has_value());
  if (!ch_res.has_value()) return;
  auto ch = std::move(*ch_res);
  CHECK_FALSE(ch->Snapshot().resources.project_trusted);

  StreamRecorder rec{*ch};

  // Initial prompt commits Session Genesis and runs bash (no user hook yet).
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "first"})
              .has_value());
  CHECK(GenesisOf(ch->Snapshot()).size() == 1U);
  const auto genesis_before = GenesisOf(ch->Snapshot());
  const auto* b0 = ToolRec(ch->Snapshot(), "b0");
  if (b0 != nullptr) CHECK(b0->success);

  // /reload adding user deny hook -> b1 denied.
  WriteFileWithParents(
      agent + "/hooks.json",
      PreToolHooksBody({MakeHookJson(
          "user-deny",
          WriteScript(dir.Path(), "user_deny.sh",
                      "echo '{\"decision\":\"deny\",\"reason\":\"user "
                      "hook blocked\"}'\n"),
          "bash")}));
  REQUIRE(SubmitChannelAndWaitPatch<ResourcesReloaded>(*ch, ReloadResources{})
              .has_value());
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "second"})
              .has_value());
  const auto* b1 = ToolRec(ch->Snapshot(), "b1");
  if (b1 != nullptr) {
    CHECK_FALSE(b1->success);
    CHECK(b1->content.find("user hook blocked") != std::string::npos);
  }

  // /reload removing user deny hook -> b2 runs again.
  std::error_code ec;
  std::filesystem::remove(agent + "/hooks.json", ec);
  REQUIRE(SubmitChannelAndWaitPatch<ResourcesReloaded>(*ch, ReloadResources{})
              .has_value());
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "third"})
              .has_value());
  const auto* b2 = ToolRec(ch->Snapshot(), "b2");
  if (b2 != nullptr) CHECK(b2->success);

  // set_project_trust kTrust -> project hook now active and denies b4.
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "fourth"})
              .has_value());
  const auto* b3 = ToolRec(ch->Snapshot(), "b3");
  if (b3 != nullptr) CHECK(b3->success);
  CHECK_FALSE(ExistsFile(proj_marker));

  REQUIRE(SubmitChannelAndWaitPatch<ResourcesReloaded>(
              *ch, SetProjectTrust{.action = ProjectTrustAction::kTrust})
              .has_value());
  CHECK(ch->Snapshot().resources.project_trusted);
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "fifth"})
              .has_value());
  const auto* b4 = ToolRec(ch->Snapshot(), "b4");
  if (b4 != nullptr) {
    CHECK_FALSE(b4->success);
    CHECK(b4->content.find("project blocked") != std::string::npos);
  }
  CHECK(ExistsFile(proj_marker));

  // set_project_trust kUntrust -> project hook disabled again; b5 runs.
  REQUIRE(SubmitChannelAndWaitPatch<ResourcesReloaded>(
              *ch, SetProjectTrust{.action = ProjectTrustAction::kUntrust})
              .has_value());
  CHECK_FALSE(ch->Snapshot().resources.project_trusted);
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "sixth"})
              .has_value());
  const auto* b5 = ToolRec(ch->Snapshot(), "b5");
  if (b5 != nullptr) CHECK(b5->success);

  // Session Genesis remained frozen across all reloads and trust flips.
  CHECK(GenesisOf(ch->Snapshot()) == genesis_before);
  VerifyPatchesMatchSnapshot(rec, ch->Snapshot());
}

TEST_CASE(
    "HookLifecycle: Host Protocol projects HookStarted and HookCompleted "
    "frames") {
  using namespace hook_life_test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws", cfg = dir.Path() + "/cfg";
  const std::string sse_dir = dir.Path() + "/sse";
  CreateDirectories(ws);
  CreateDirectories(sse_dir);

  sse::WriteTurns(sse_dir,
                  std::vector<std::string>{
                      sse::BashTurn("hb", R"({"command":"echo host-wire"})"),
                      sse::ChatTurn("host done")});

  const std::string guard_s =
      WriteScript(dir.Path(), "host_guard.sh", "exit 0\n");
  WriteFileWithParents(
      cfg + "/hooks.json",
      PreToolHooksBody({MakeHookJson("host-guard", guard_s, "bash", {}, {},
                                     "guard label")}));

  EventLoop loop;
  pike::test::HostTestClient client{loop};
  const std::vector<std::string> env = {
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_CONFIG_DIR=" + cfg,
      "PIKE_SESSION_DIR=" + dir.Path() + "/sessions",
  };
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                             "--provider", "mock", "--model", "mock/mock-a"},
                            env, ws));
  client.SendRequest("init", "initialize", [](pike::json::Writer& w) {
    w.Field("protocol_version", pike::cli::kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  client.SendRequest("p1", "submit_prompt",
                     [](pike::json::Writer& w) { w.Field("prompt", "go"); });
  std::vector<std::string> skipped;
  const std::string started_line = client.WaitPatch("hook_started", &skipped);
  const std::string completed_line =
      client.WaitPatch("hook_completed", &skipped);
  (void)client.WaitPatch("run_finished", &skipped);
  client.Close();

  pike::test::AssertJsonLineSnakeCase(started_line);
  pike::test::AssertJsonLineSnakeCase(completed_line);
  const auto s_doc = pike::json::ParseDoc(started_line);
  const auto c_doc = pike::json::ParseDoc(completed_line);
  REQUIRE(s_doc.has_value());
  REQUIRE(c_doc.has_value());
  const auto sp = s_doc->Root().Find("patch");
  const auto cp = c_doc->Root().Find("patch");
  CHECK(sp.GetString("kind") ==
        std::optional<std::string_view>{"hook_started"});
  CHECK(cp.GetString("kind") ==
        std::optional<std::string_view>{"hook_completed"});
  const auto run_id = sp.GetString("hook_run_id");
  CHECK(run_id.has_value());
  CHECK(run_id == cp.GetString("hook_run_id"));
  CHECK(sp.GetString("status") == std::optional<std::string_view>{"running"});
  CHECK(cp.GetString("status") == std::optional<std::string_view>{"completed"});
  CHECK(sp.GetString("name") == std::optional<std::string_view>{"host-guard"});
  CHECK(sp.GetString("status_message") ==
        std::optional<std::string_view>{"guard label"});
  CHECK(sp.GetString("tool_call_id") == std::optional<std::string_view>{"hb"});
  CHECK(sp.GetString("source") == std::optional<std::string_view>{"user"});
  CHECK(cp.Find("entries").IsArray());
  CHECK(cp.GetUint64("duration_ms").has_value());
}

TEST_CASE(
    "HookLifecycle: Orphaned Pipe holder on hook normal exit drains in "
    "200ms window without blocking tool") {
  using namespace hook_life_test;
  SessionRig rig;
  const std::string gc_pid_file = rig.root.Path() + "/orphan-gc.pid";
  const std::string script = WriteScript(rig.root.Path(), "fork_pipe_holder.sh",
                                         "( trap '' TERM; sleep 30 ) &\n"
                                         "echo \"$!\" > \"" +
                                             gc_pid_file +
                                             "\"\n"
                                             "exit 0\n");
  rig.WriteUserHooks({MakeHookJson("fork-bg", script, "bash")});

  rig.Open({
      .turns = {pike::test::ToolTurn({BashCall("b1", "echo post-orphan")}),
                pike::test::TextTurn("done")},
  });
  std::vector<HookCompleted> completed;
  auto sub = pike::test::OnPatch<HookCompleted>(
      rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
  const auto t0 = EventLoop::Now();
  REQUIRE(rig.RunPrompt());
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              EventLoop::Now() - t0)
                              .count();
  CHECK(elapsed_ms < 6000);
  const auto* r = ToolRec(rig.C().Snapshot(), "b1");
  if (r != nullptr) CHECK(r->success);
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].status == "completed");
  CHECK(PumpUntil(
      rig.loop,
      [&] {
        auto pid = ReadPidFile(gc_pid_file);
        return pid.has_value() && ProcessGone(*pid);
      },
      4s));
}
