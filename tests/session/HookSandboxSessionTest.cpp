#include "HookTestHelpers.hpp"
#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hook_sandbox_sess_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SetExecutionPolicy;
using pike::session::SubmitPrompt;
using pike::tools::ExecutionPolicy;
using pike::tools::ToolPipeline;

std::string WritePyHook(const std::string& dir, std::string_view name,
                        std::string_view body) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = "#!/usr/bin/env python3\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string HookEntryJson(std::string_view name, const std::string& script,
                          const std::map<std::string, std::string>& env = {},
                          std::string_view sandbox_json = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (!env.empty()) w.StrMapField("env", env);
  if (!sandbox_json.empty()) w.RawField("sandbox", sandbox_json);
  w.EndObject();
  return w.Finish();
}

std::string HooksFileBody(std::string_view event,
                          const std::vector<std::string>& entries,
                          std::string_view top_sandbox_json = {}) {
  std::string out = "{";
  if (!top_sandbox_json.empty()) {
    out += "\"sandbox\":";
    out.append(top_sandbox_json);
    out.push_back(',');
  }
  out += "\"hooks\":{\"" + std::string{event} + "\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out += "]}}";
  return out;
}

// Flexible write/read probe script. Target paths come from env T_<NAME> and
// probe outcome JSON is written to PROBE_OUT (which sits in a directory the
// hook is allowed to write). Writes report true on success, false only on
// kernel PermissionError so genuine script/runtime bugs fail loudly.
constexpr std::string_view kWriteProbePy = R"PY(
import json, os

def tw(p):
    if not p:
        return None
    try:
        d = os.path.dirname(p)
        if d:
            os.makedirs(d, exist_ok=True)
        with open(p, "w") as f:
            f.write("ok")
        return True
    except PermissionError:
        return False

out = {}
for k in ("cwd", "outside", "extra_rw", "extra_ro", "tmp", "custom"):
    v = tw(os.environ.get("T_" + k.upper(), ""))
    if v is not None:
        out[k] = v

rf = os.environ.get("READ_TARGET", "")
if rf:
    try:
        with open(rf, "r") as f:
            out["read_ok"] = (f.read() == "readable-secret")
    except OSError:
        out["read_ok"] = False

with open(os.environ["PROBE_OUT"], "w") as f:
    json.dump(out, f)
)PY";

constexpr std::string_view kLimitsProbePy = R"PY(
import json, os, resource

out = {
    "as_soft": resource.getrlimit(resource.RLIMIT_AS)[0],
    "nproc_soft": resource.getrlimit(resource.RLIMIT_NPROC)[0],
}
with open(os.environ["PROBE_OUT"], "w") as f:
    json.dump(out, f)
)PY";

struct ProbeResult {
  std::map<std::string, bool> booleans{};
  std::map<std::string, std::int64_t> ints{};

  bool Bool(std::string_view k) const {
    const auto it = booleans.find(std::string{k});
    return it != booleans.end() && it->second;
  }
};

ProbeResult ReadProbeJson(const std::string& path) {
  REQUIRE(pike::test::HookFileExists(path));
  auto raw = pike::ReadFileToString(path);
  REQUIRE(raw.has_value());
  auto doc = pike::json::ParseDoc(*raw);
  REQUIRE(doc.has_value());
  ProbeResult r{};
  for (auto it = doc->Root().ObjectIter(); it.Next();) {
    const auto b = it.Value().AsBool();
    if (b.has_value()) {
      r.booleans[std::string{it.Key()}] = *b;
      continue;
    }
    const auto i = it.Value().AsInt64();
    if (i.has_value()) {
      r.ints[std::string{it.Key()}] = *i;
    }
  }
  return r;
}

struct HookSandboxRig {
  TempDir root{};
  // Non-/tmp directories so allow_tmp=true never confounds outside-root checks.
  TempDir outside_dir{"/var/tmp/pike-hook-sb-out-XXXXXX"};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  HookSandboxRig() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  ~HookSandboxRig() { Close(); }

  void Close() {
    coord.reset();
    pipe.reset();
    models.reset();
    PumpUntilChildrenReaped(loop);
  }

  void WriteUserHooksRaw(std::string_view raw) {
    WriteFileWithParents(cdir + "/hooks.json", std::string{raw});
  }

  void WriteProjectHooksRaw(std::string_view raw) {
    WriteFileWithParents(ws + "/.pike/hooks.json", std::string{raw});
  }

  void Open(pike::ai::MockScript script, ExecutionPolicy policy,
            std::optional<bool> project_trust = std::nullopt) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = std::move(policy);
    cfg.allow_interactions = true;
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = project_trust;
    cfg.resources = ro;

    auto spec = pike::session::SessionOpenSpec::InMemory("hook-sandbox-sess");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  bool SubmitAndSettle(std::string_view text = "go") {
    if (coord == nullptr) return false;
    if (!coord->Submit(SubmitPrompt{.prompt = std::string{text}}).has_value()) {
      return false;
    }
    return PumpUntil(loop, [&] { return coord->turn_settled(); }, 30s);
  }
};

ExecutionPolicy FullAccessWithRoots(std::vector<std::string> extra_roots = {},
                                    std::vector<std::string> ro_roots = {}) {
  ExecutionPolicy p = ExecutionPolicy::FullAccess();
  p.extra_roots = std::move(extra_roots);
  p.extra_read_roots = std::move(ro_roots);
  return p;
}

pike::ai::MockScript OneBashTurn(std::string_view cmd = "echo hook-sb-ok") {
  return {.turns = {ToolTurn({BashCall("b_sb_1", std::string{cmd})}),
                    TextTurn("done")}};
}

}  // namespace hook_sandbox_sess_test

TEST_CASE("HookSandbox: default and disabled sandbox run hooks unsandboxed") {
  using namespace hook_sandbox_sess_test;

  for (bool explicit_disabled : {false, true}) {
    CAPTURE(explicit_disabled);
    HookSandboxRig rig;
    const std::string probe_out = rig.ws + "/unsandboxed_probe.json";
    const std::string outside_target =
        rig.outside_dir.Path() + "/free_outside.txt";
    const std::string cwd_target = rig.ws + "/free_cwd/sub/file.txt";
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    std::map<std::string, std::string> env_map{
        {"PROBE_OUT", probe_out},
        {"T_CWD", cwd_target},
        {"T_OUTSIDE", outside_target},
    };
    const std::string sb_json =
        explicit_disabled
            ? R"({"enabled":false,"max_memory_bytes":805306368,"max_processes":10})"
            : std::string{};
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("unsb", script, env_map, sb_json)}, ""));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());
    CHECK(rig.coord->Snapshot().last_outcome == RunOutcome::kCompleted);

    const ProbeResult r = ReadProbeJson(probe_out);
    CHECK(r.Bool("cwd"));
    CHECK(r.Bool("outside"));
    CHECK(pike::test::HookFileExists(cwd_target));
    CHECK(pike::test::HookFileExists(outside_target));
    rig.Close();
  }
}

TEST_CASE(
    "HookSandbox: top-level sandbox confines writes to cwd and active "
    "Execution Policy extra_roots") {
  using namespace hook_sandbox_sess_test;
  const bool ll = pike::test::HookLandlockAbiSupported();
  INFO("Landlock ABI supported: ", ll);

  SUBCASE(
      "writable empty roots allow cwd + extra_roots, deny outside and /tmp") {
    HookSandboxRig rig;
    TempDir extra_rw{"/var/tmp/pike-hook-sb-rw-XXXXXX"};
    TempDir extra_ro{"/var/tmp/pike-hook-sb-ro-XXXXXX"};
    REQUIRE(!extra_rw.Path().empty());
    REQUIRE(!extra_ro.Path().empty());
    const std::string ro_file = extra_ro.Path() + "/secret.txt";
    WriteFile(ro_file, "readable-secret");

    const std::string tmp_probe =
        "/tmp/pike-hook-sb-deny-" +
        std::to_string(static_cast<long long>(::getpid())) + "/t.txt";
    const std::string probe_out = rig.ws + "/top_probe.json";
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    std::map<std::string, std::string> env_map{
        {"PROBE_OUT", probe_out},
        {"T_CWD", rig.ws + "/in/sub/cwd_ok.txt"},
        {"T_OUTSIDE", rig.outside_dir.Path() + "/denied.txt"},
        {"T_EXTRA_RW", extra_rw.Path() + "/sub/rw_ok.txt"},
        {"T_EXTRA_RO", extra_ro.Path() + "/ro_denied.txt"},
        {"T_TMP", tmp_probe},
        {"READ_TARGET", ro_file},
    };
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("top-sb", script, env_map)},
        R"({"enabled":true,"allow_tmp":false})"));

    rig.Open(OneBashTurn(),
             FullAccessWithRoots({extra_rw.Path()}, {extra_ro.Path()}));
    REQUIRE(rig.SubmitAndSettle());
    CHECK(rig.coord->Snapshot().last_outcome == RunOutcome::kCompleted);

    const ProbeResult r = ReadProbeJson(probe_out);
    CHECK(r.Bool("cwd"));
    CHECK(r.Bool("extra_rw"));
    CHECK(r.Bool("read_ok"));
    CHECK(pike::test::HookFileExists(rig.ws + "/in/sub/cwd_ok.txt"));
    CHECK(pike::test::HookFileExists(extra_rw.Path() + "/sub/rw_ok.txt"));
    if (ll) {
      CHECK_FALSE(r.Bool("outside"));
      CHECK_FALSE(r.Bool("extra_ro"));
      CHECK_FALSE(r.Bool("tmp"));
      CHECK_FALSE(
          pike::test::HookFileExists(rig.outside_dir.Path() + "/denied.txt"));
      CHECK_FALSE(
          pike::test::HookFileExists(extra_ro.Path() + "/ro_denied.txt"));
    } else {
      MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
    }
    rig.Close();
  }

  SUBCASE(
      "mid-session SetExecutionPolicy updates writable roots without "
      "staleness") {
    HookSandboxRig rig;
    TempDir extra_a{"/var/tmp/pike-hook-sb-a-XXXXXX"};
    TempDir extra_b{"/var/tmp/pike-hook-sb-b-XXXXXX"};
    REQUIRE(!extra_a.Path().empty());
    REQUIRE(!extra_b.Path().empty());

    const std::string probe_out = rig.ws + "/policy_switch_probe.json";
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    std::map<std::string, std::string> env_map{
        {"PROBE_OUT", probe_out},
        {"T_EXTRA_RW", extra_b.Path() + "/b_ok.txt"},
        {"T_OUTSIDE", extra_a.Path() + "/a_now_outside.txt"},
    };
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("policy-sb", script, env_map)},
        R"({"enabled":true,"allow_tmp":false})"));

    // Initial policy allows extra_a; hook would succeed on extra_a before
    // switch.
    rig.Open(OneBashTurn(), FullAccessWithRoots({extra_a.Path()}));
    ExecutionPolicy switched = FullAccessWithRoots({extra_b.Path()});
    REQUIRE(
        rig.coord->Submit(SetExecutionPolicy{.policy = switched}).has_value());

    REQUIRE(rig.SubmitAndSettle());
    const ProbeResult r = ReadProbeJson(probe_out);
    CHECK(r.Bool("extra_rw"));
    CHECK(pike::test::HookFileExists(extra_b.Path() + "/b_ok.txt"));
    if (ll) {
      CHECK_FALSE(r.Bool("outside"));
      CHECK_FALSE(
          pike::test::HookFileExists(extra_a.Path() + "/a_now_outside.txt"));
    } else {
      MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
    }
    rig.Close();
  }
}

TEST_CASE(
    "HookSandbox: per-hook override and explicit writable_paths with "
    "allow_tmp") {
  using namespace hook_sandbox_sess_test;
  const bool ll = pike::test::HookLandlockAbiSupported();
  INFO("Landlock ABI supported: ", ll);

  SUBCASE("per-hook sandbox enabled:false overrides enabled top-level") {
    HookSandboxRig rig;
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    const std::string ov_out = rig.ws + "/override_probe.json";
    const std::string inh_out = rig.ws + "/inherit_probe.json";
    const std::string ov_target =
        rig.outside_dir.Path() + "/override_outside.txt";
    const std::string inh_target =
        rig.outside_dir.Path() + "/inherit_outside.txt";

    std::map<std::string, std::string> ov_env{{"PROBE_OUT", ov_out},
                                              {"T_OUTSIDE", ov_target}};
    std::map<std::string, std::string> inh_env{
        {"PROBE_OUT", inh_out},
        {"T_OUTSIDE", inh_target},
        {"T_CWD", rig.ws + "/inh_cwd.txt"},
    };
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use",
        {HookEntryJson("ov", script, ov_env, R"({"enabled":false})"),
         HookEntryJson("inh", script, inh_env)},
        R"({"enabled":true})"));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());

    const ProbeResult ov = ReadProbeJson(ov_out);
    const ProbeResult inh = ReadProbeJson(inh_out);
    // Override hook is unsandboxed -> outside write always succeeds.
    CHECK(ov.Bool("outside"));
    CHECK(pike::test::HookFileExists(ov_target));
    CHECK(inh.Bool("cwd"));
    if (ll) {
      // Top-level enabled:true defaults allow_tmp:true (allows /tmp, not
      // /var/tmp).
      CHECK_FALSE(inh.Bool("outside"));
      CHECK_FALSE(pike::test::HookFileExists(inh_target));
    } else {
      MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
    }
    rig.Close();
  }

  SUBCASE(
      "explicit writable_paths omit cwd and deny /tmp when allow_tmp false") {
    HookSandboxRig rig;
    TempDir explicit_dir{"/var/tmp/pike-hook-sb-exp-XXXXXX"};
    REQUIRE(!explicit_dir.Path().empty());
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    const std::string probe_out = explicit_dir.Path() + "/probe_out.json";
    const std::string tmp_target =
        "/tmp/pike-hook-sb-exp-deny-" +
        std::to_string(static_cast<long long>(::getpid())) + "/nope.txt";

    // Include one absolute dir and one relative dir ("rel_w" against cwd).
    // Landlock allowlists paths that exist at spawn time, so pre-create rel_w.
    CreateDirectories(rig.ws + "/rel_w");
    const std::string sb_json =
        std::string{
            "{\"enabled\":true,\"allow_tmp\":false,\"writable_paths\":[\""} +
        explicit_dir.Path() + "\",\"rel_w\"]}";
    std::map<std::string, std::string> env_map{
        {"PROBE_OUT", probe_out},
        {"T_CUSTOM", explicit_dir.Path() + "/sub/ok.txt"},
        {"T_CWD", rig.ws + "/rel_w/rel_ok.txt"},
        {"T_EXTRA_RO", rig.ws + "/should_not_write.txt"},
        {"T_TMP", tmp_target},
    };
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("exp-sb", script, env_map, sb_json)}));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());

    const ProbeResult r = ReadProbeJson(probe_out);
    CHECK(r.Bool("custom"));
    CHECK(r.Bool(
        "cwd"));  // relative writable_paths entry resolved to <cwd>/rel_w
    CHECK(pike::test::HookFileExists(explicit_dir.Path() + "/sub/ok.txt"));
    CHECK(pike::test::HookFileExists(rig.ws + "/rel_w/rel_ok.txt"));
    if (ll) {
      // cwd itself is NOT implicitly added when writable_paths non-empty.
      CHECK_FALSE(r.Bool("extra_ro"));
      CHECK_FALSE(r.Bool("tmp"));
      CHECK_FALSE(pike::test::HookFileExists(rig.ws + "/should_not_write.txt"));
      CHECK_FALSE(pike::test::HookFileExists(tmp_target));
    } else {
      MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
    }
    rig.Close();
  }

  SUBCASE("explicit writable_paths with allow_tmp true also allows /tmp") {
    HookSandboxRig rig;
    TempDir explicit_dir{"/var/tmp/pike-hook-sb-expt-XXXXXX"};
    TempDir tmp_ok{"/tmp/pike-hook-sb-tmp-XXXXXX"};
    REQUIRE(!explicit_dir.Path().empty());
    REQUIRE(!tmp_ok.Path().empty());
    const std::string script =
        WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
    const std::string probe_out = explicit_dir.Path() + "/probe_out.json";
    const std::string sb_json =
        std::string{
            "{\"enabled\":true,\"allow_tmp\":true,\"writable_paths\":[\""} +
        explicit_dir.Path() + "\"]}";
    std::map<std::string, std::string> env_map{
        {"PROBE_OUT", probe_out},
        {"T_CUSTOM", explicit_dir.Path() + "/c.txt"},
        {"T_TMP", tmp_ok.Path() + "/sub/t.txt"},
        {"T_OUTSIDE", rig.outside_dir.Path() + "/not-allowed-outside.txt"},
    };
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("exp-tmp", script, env_map, sb_json)}));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());

    const ProbeResult r = ReadProbeJson(probe_out);
    CHECK(r.Bool("custom"));
    CHECK(r.Bool("tmp"));
    CHECK(pike::test::HookFileExists(explicit_dir.Path() + "/c.txt"));
    CHECK(pike::test::HookFileExists(tmp_ok.Path() + "/sub/t.txt"));
    if (ll) {
      CHECK_FALSE(r.Bool("outside"));
      CHECK_FALSE(pike::test::HookFileExists(rig.outside_dir.Path() +
                                             "/not-allowed-outside.txt"));
    } else {
      MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
    }
    rig.Close();
  }
}

TEST_CASE("HookSandbox: rlimits propagate only when sandbox enabled") {
  using namespace hook_sandbox_sess_test;

  constexpr std::uint64_t kMemBytes = 768ULL * 1024ULL * 1024ULL;  // 805306368
  constexpr std::uint64_t kMaxProcs = 12345ULL;
  const std::string sb_json =
      std::string{"{\"enabled\":true,\"max_memory_bytes\":"} +
      std::to_string(kMemBytes) +
      ",\"max_processes\":" + std::to_string(kMaxProcs) + "}";

  SUBCASE("enabled sandbox sets exact RLIMIT_AS and RLIMIT_NPROC") {
    HookSandboxRig rig;
    const std::string probe_out = rig.ws + "/limits_on.json";
    const std::string script =
        WritePyHook(rig.root.Path(), "lim.py", kLimitsProbePy);
    std::map<std::string, std::string> env_map{{"PROBE_OUT", probe_out}};
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("lim-on", script, env_map, sb_json)}));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());

    const ProbeResult r = ReadProbeJson(probe_out);
    if (r.ints.count("as_soft") != 1U || r.ints.count("nproc_soft") != 1U) {
      FAIL("missing rlimit numbers in hook probe output");
      rig.Close();
      return;
    }
    CHECK(r.ints.at("as_soft") == static_cast<std::int64_t>(kMemBytes));
    CHECK(r.ints.at("nproc_soft") == static_cast<std::int64_t>(kMaxProcs));
    rig.Close();
  }

  SUBCASE("disabled sandbox ignores non-default memory and process limits") {
    HookSandboxRig rig;
    const std::string probe_out = rig.ws + "/limits_off.json";
    const std::string script =
        WritePyHook(rig.root.Path(), "lim.py", kLimitsProbePy);
    std::map<std::string, std::string> env_map{{"PROBE_OUT", probe_out}};
    std::string off_json = sb_json;
    off_json.replace(off_json.find("true"), 4, "false");
    rig.WriteUserHooksRaw(HooksFileBody(
        "pre_tool_use", {HookEntryJson("lim-off", script, env_map, off_json)}));

    rig.Open(OneBashTurn(), FullAccessWithRoots());
    REQUIRE(rig.SubmitAndSettle());

    const ProbeResult r = ReadProbeJson(probe_out);
    if (r.ints.count("as_soft") != 1U) {
      FAIL("missing rlimit numbers in hook probe output");
      rig.Close();
      return;
    }
    CHECK(r.ints.at("as_soft") != static_cast<std::int64_t>(kMemBytes));
    rig.Close();
  }
}

TEST_CASE("HookSandbox: user and trusted project sources both apply sandbox") {
  using namespace hook_sandbox_sess_test;
  const bool ll = pike::test::HookLandlockAbiSupported();
  INFO("Landlock ABI supported: ", ll);

  HookSandboxRig rig;
  const std::string script =
      WritePyHook(rig.root.Path(), "probe.py", kWriteProbePy);
  const std::string u_out = rig.ws + "/user_probe.json";
  const std::string p_out = rig.ws + "/proj_probe.json";
  const std::string u_target = rig.outside_dir.Path() + "/u_escape.txt";
  const std::string p_target = rig.outside_dir.Path() + "/p_escape.txt";

  // User hook inherits user top-level sandbox; project hook uses its own
  // per-hook sandbox (project file has no top-level sandbox).
  rig.WriteUserHooksRaw(
      HooksFileBody("pre_tool_use",
                    {HookEntryJson("u-guard", script,
                                   {{"PROBE_OUT", u_out},
                                    {"T_CWD", rig.ws + "/u_in.txt"},
                                    {"T_OUTSIDE", u_target}})},
                    R"({"enabled":true,"allow_tmp":false})"));
  rig.WriteProjectHooksRaw(
      HooksFileBody("pre_tool_use",
                    {HookEntryJson("p-guard", script,
                                   {{"PROBE_OUT", p_out},
                                    {"T_CWD", rig.ws + "/p_in.txt"},
                                    {"T_OUTSIDE", p_target}},
                                   R"({"enabled":true,"allow_tmp":false})")}));

  rig.Open(OneBashTurn(), FullAccessWithRoots(), /*project_trust=*/true);
  REQUIRE(rig.SubmitAndSettle());
  CHECK(rig.coord->Snapshot().last_outcome == RunOutcome::kCompleted);

  const ProbeResult u = ReadProbeJson(u_out);
  const ProbeResult p = ReadProbeJson(p_out);
  CHECK(u.Bool("cwd"));
  CHECK(p.Bool("cwd"));
  CHECK(pike::test::HookFileExists(rig.ws + "/u_in.txt"));
  CHECK(pike::test::HookFileExists(rig.ws + "/p_in.txt"));
  if (ll) {
    CHECK_FALSE(u.Bool("outside"));
    CHECK_FALSE(p.Bool("outside"));
    CHECK_FALSE(pike::test::HookFileExists(u_target));
    CHECK_FALSE(pike::test::HookFileExists(p_target));
  } else {
    MESSAGE("Landlock unsupported on host: write-denial assertions skipped");
  }
  rig.Close();
}
