#include "MockProviderEnvironment.hpp"
#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_pc_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::ErrorCode;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::SessionCoordinator;
using pike::tools::ToolPipeline;

constexpr std::string_view kFocusMarker = "Additional focus for this summary: ";

bool FileExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::path{p}, ec);
}

std::string WriteShScript(const std::string& dir, std::string_view name,
                          std::string_view body) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string HookJson(std::string_view name, const std::string& script,
                     std::string_view matcher = {},
                     std::string_view extra_json = {},
                     const std::map<std::string, std::string>& env_kv = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  if (!matcher.empty()) w.Field("matcher", std::string{matcher});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (!env_kv.empty()) {
    w.BeginObject("env");
    for (const auto& [k, v] : env_kv) w.Field(k, v);
    w.EndObject();
  }
  if (!extra_json.empty()) {
    const auto extra = pike::json::ParseDoc(extra_json);
    REQUIRE(extra.has_value());
    if (extra.has_value()) {
      auto it = extra->Root().ObjectIter();
      while (it.Next()) w.RawField(it.Key(), it.Value().AsRawJson());
    }
  }
  w.EndObject();
  return w.Finish();
}

// Standard capture hook script body: appends each stdin JSON line to
// $HOOK_IN and copies $HOOK_OUT (pre-built JSON) to stdout.
std::string WriteCaptureScript(const std::string& dir, std::string_view name,
                               std::string_view prefix_sh = {}) {
  std::string body{prefix_sh};
  body += "cat >> \"$HOOK_IN\"\ncat \"$HOOK_OUT\"\n";
  return WriteShScript(dir, name, body);
}

std::string CaptureHookJson(std::string_view name, const std::string& dir,
                            std::string_view script_name,
                            std::string_view stdin_path,
                            std::string_view stdout_json,
                            std::string_view matcher = {},
                            std::string_view extra_json = {},
                            std::string_view prefix_sh = {}) {
  const std::string out_path =
      dir + "/" + std::string{script_name} + ".out.json";
  WriteFile(out_path, std::string{stdout_json});
  const std::string script = WriteCaptureScript(dir, script_name, prefix_sh);
  return HookJson(
      name, script, matcher, extra_json,
      {{"HOOK_IN", std::string{stdin_path}}, {"HOOK_OUT", out_path}});
}

std::vector<pike::json::Value> ReadJsonLines(const std::string& path) {
  std::vector<pike::json::Value> out;
  const std::string raw = ReadFileOrEmpty(path);
  std::size_t pos = 0;
  while (pos < raw.size()) {
    std::size_t nl = raw.find('\n', pos);
    if (nl == std::string::npos) nl = raw.size();
    const std::string_view line{raw.data() + pos, nl - pos};
    if (line.find_first_not_of(" \t\r") != std::string_view::npos) {
      out.push_back(ParseJson(line));
    }
    pos = nl + 1;
  }
  return out;
}

std::vector<std::string> ReadLines(const std::string& path) {
  std::vector<std::string> out;
  const std::string raw = ReadFileOrEmpty(path);
  std::size_t pos = 0;
  while (pos < raw.size()) {
    std::size_t nl = raw.find('\n', pos);
    if (nl == std::string::npos) nl = raw.size();
    if (nl > pos) out.emplace_back(raw.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

bool HasEntry(const std::vector<pike::tools::HookEntry>& entries,
              std::string_view kind, std::string_view text_needle = {}) {
  for (const auto& e : entries) {
    if (e.kind == kind && (text_needle.empty() ||
                           e.text.find(text_needle) != std::string::npos)) {
      return true;
    }
  }
  return false;
}

bool AnyEntryKind(const std::vector<pike::tools::HookEntry>& entries,
                  std::string_view kind) {
  for (const auto& e : entries) {
    if (e.kind == kind) return true;
  }
  return false;
}

void PumpFor(EventLoop& loop, std::chrono::milliseconds duration) {
  const auto dl = EventLoop::Now() + duration;
  while (EventLoop::Now() < dl) {
    if (!PumpTick(loop, dl, std::chrono::milliseconds{20}).has_value()) break;
  }
}

std::vector<pike::session::SessionGenesisRecord> GenesisRecords(
    const pike::session::ReadModelBase& snap) {
  std::vector<pike::session::SessionGenesisRecord> out;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<pike::session::SessionGenesisRecord>(
            *entry.record)) {
      out.push_back(
          std::get<pike::session::SessionGenesisRecord>(*entry.record));
    }
  }
  return out;
}

std::string EventHooksBody(std::string_view event,
                           const std::vector<std::string>& entries) {
  std::string out = "{\"hooks\":{\"" + std::string{event} + "\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}}");
  return out;
}

std::string RequireStr(const pike::json::Value& obj, std::string_view key) {
  const auto s = obj.GetString(key);
  REQUIRE(s.has_value());
  return s.has_value() ? std::string{*s} : std::string{};
}

std::vector<std::string> SummaryCustomInstructions(
    std::span<const pike::ai::InferenceRequest> reqs, std::size_t from) {
  std::vector<std::string> out;
  const std::string marker{kFocusMarker};
  for (std::size_t i = from; i < reqs.size(); ++i) {
    if (reqs[i].system.find("context compaction summarizer") ==
        std::string::npos) {
      continue;
    }
    for (const auto& m : reqs[i].messages) {
      const std::size_t pos = m.content.find(marker);
      if (pos != std::string::npos) {
        out.push_back(m.content.substr(pos + marker.size()));
      }
    }
  }
  return out;
}

[[maybe_unused]] std::size_t CountSummaryRequests(
    std::span<const pike::ai::InferenceRequest> reqs, std::size_t from) {
  std::size_t n = 0;
  for (std::size_t i = from; i < reqs.size(); ++i) {
    if (reqs[i].system.find("context compaction summarizer") !=
        std::string::npos) {
      ++n;
    }
  }
  return n;
}

struct Env {
  TempDir root{};
  std::string ws;
  std::string cdir;
  std::string sdir;
  ScopedEnv home_env;
  ScopedEnv depth_env;
  ScopedEnv state_env;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  Env()
      : ws(root.Path() + "/ws"),
        cdir(root.Path() + "/cfg"),
        sdir(root.Path() + "/sessions"),
        home_env("HOME", root.Path() + "/home"),
        depth_env("PIKE_HOOK_DEPTH", std::nullopt),
        state_env("PIKE_STATE_DIR", root.Path() + "/state") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
    CreateDirectories(sdir);
  }

  ~Env() {
    coord.reset();
    PumpUntilChildrenReaped(loop);
    pipe.reset();
    models.reset();
  }

  void WriteUserHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(cdir + "/hooks.json",
                         EventHooksBody("pre_compact", entries));
  }

  void WriteProjectHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(ws + "/.pike/hooks.json",
                         EventHooksBody("pre_compact", entries));
  }

  void Open(pike::ai::MockScript script,
            pike::session::SessionCoordinator::Config cfg =
                pike::session::SessionCoordinator::Config{.model = "mock-model",
                                                          .provider = "mock"},
            bool project_trusted = true, std::size_t keep_recent_tokens = 7,
            std::size_t reserve_tokens = 16000) {
    if (cfg.model.empty()) cfg.model = "mock-model";
    if (cfg.provider.empty()) cfg.provider = "mock";
    pike::json::Writer sw;
    sw.BeginObject();
    sw.BeginObject("compaction");
    sw.Field("enabled", true);
    sw.Field("reserve_tokens", reserve_tokens);
    sw.Field("keep_recent_tokens", keep_recent_tokens);
    sw.EndObject();
    sw.EndObject();
    WriteFileWithParents(cdir + "/config.json", sw.Finish());
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.artifacts_dir = root.Path() + "/artifacts";
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));

    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = project_trusted;
    cfg.resources = std::move(ro);

    auto spec = pike::session::SessionOpenSpec::New("hook-pc-sess", sdir);
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  SessionCoordinator& C() {
    REQUIRE(coord != nullptr);
    return *coord;
  }

  pike::session::CompactionFinished CompactWait(
      const pike::session::CompactSession& cmd =
          pike::session::CompactSession{}) {
    std::optional<pike::session::CompactionFinished> fin;
    auto sub = OnPatch<pike::session::CompactionFinished>(
        C(), [&](const pike::session::CompactionFinished& f) { fin = f; });
    REQUIRE(C().Submit(cmd).has_value());
    REQUIRE(PumpUntil(loop, [&] { return fin.has_value(); }, 15s));
    return fin.value_or(pike::session::CompactionFinished{});
  }
};

TEST_CASE(
    "HookPreCompact: manual /compact injects hook additional_context into "
    "summarizer instructions") {
  using namespace pike::session;
  hook_pc_test::Env env;
  const std::string in_file = env.root.Path() + "/hook-stdin.json";
  const std::string script = hook_pc_test::WriteShScript(
      env.root.Path(), "pc_capture.sh",
      "cat > \"$HOOK_IN_FILE\"\n"
      "printf '%s' '{\"additional_context\":\"RETENTION_RULE_MANUAL\"}'\n");
  env.WriteUserHooks({hook_pc_test::HookJson("pc-user", script, "*", "",
                                             {{"HOOK_IN_FILE", in_file}})});

  auto cfg = pike::session::SessionCoordinator::Config{.model = "mock-model",
                                                       .provider = "mock"};
  env.Open({.turns = {TextTurn("ans 1"), TextTurn("ans 2"),
                      TextTurn("MANUAL_SUM"), TextTurn("MANUAL_SUM_2")}},
           std::move(cfg));

  REQUIRE(PromptSync(env.loop, env.C(), "req 1").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "req 2").has_value());
  const auto reqs_before = env.models->Inference().RecordedRequests().size();
  const auto fin = env.CompactWait(CompactSession{});
  CHECK(fin.success);
  CHECK_FALSE(fin.aborted);

  REQUIRE(hook_pc_test::FileExists(in_file));
  const auto input = ParseJson(ReadFileOrEmpty(in_file));
  CHECK(hook_pc_test::RequireStr(input, "event") == "pre_compact");
  CHECK(hook_pc_test::RequireStr(input, "trigger") == "manual");
  CHECK_FALSE(input.GetString("trigger") ==
              std::optional<std::string_view>{"threshold"});
  CHECK_FALSE(hook_pc_test::RequireStr(input, "session_id").empty());
  CHECK_FALSE(hook_pc_test::RequireStr(input, "turn_id").empty());
  CHECK(hook_pc_test::RequireStr(input, "cwd") == env.ws);
  const auto* loc = input.Find("session_locator");
  REQUIRE(loc != nullptr);
  if (loc != nullptr) CHECK(loc->IsString());
  CHECK(hook_pc_test::RequireStr(input, "model") == "mock-model");
  CHECK(hook_pc_test::RequireStr(input, "execution_policy") == "full_access");

  const auto reqs = env.models->Inference().RecordedRequests();
  const auto instrs =
      hook_pc_test::SummaryCustomInstructions(reqs, reqs_before);
  CHECK_FALSE(instrs.empty());
  if (instrs.empty()) return;
  CHECK(instrs.back().find("RETENTION_RULE_MANUAL") != std::string::npos);
}

std::string ContextStdout(std::string_view additional_context,
                          std::string_view system_message = {},
                          std::string_view decision = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!decision.empty()) w.Field("decision", decision);
  if (!additional_context.empty()) {
    w.Field("additional_context", additional_context);
  }
  if (!system_message.empty()) {
    w.Field("system_message", system_message);
  }
  w.EndObject();
  return w.Finish();
}

TEST_CASE(
    "HookPreCompact: proactive threshold and overflow map trigger and inject "
    "retention context") {
  using namespace pike::session;

  SUBCASE("proactive threshold maps to trigger proactive") {
    hook_pc_test::Env env;
    const std::string in_file = env.root.Path() + "/proactive-stdin.jsonl";
    env.WriteUserHooks({hook_pc_test::CaptureHookJson(
        "pc-proactive", env.root.Path(), "pc_pro.sh", in_file,
        hook_pc_test::ContextStdout("RETENTION_RULE_PROACTIVE"), "proactive")});

    env.Open({.turns = {UsageTurn("r1", {.input = 5000,
                                         .output = 1000,
                                         .cache_read = 79000,
                                         .total_tokens = 85000}),
                        TextTurn("PROACTIVE_SUM"), TextTurn("r2_after")},
              .models = {{.id = "mock-model",
                          .provider = "mock",
                          .context_window = 100000}}},
             {}, true, /*keep_recent_tokens=*/1, /*reserve_tokens=*/16000);

    REQUIRE(PromptSync(env.loop, env.C(), "turn 1").has_value());
    CHECK(Boundaries(env.C().Snapshot()).empty());
    const std::size_t reqs_before =
        env.models->Inference().RecordedRequests().size();

    REQUIRE(PromptSync(env.loop, env.C(), "turn 2").has_value());
    REQUIRE(Boundaries(env.C().Snapshot()).size() == 1U);

    const auto lines = hook_pc_test::ReadJsonLines(in_file);
    REQUIRE(lines.size() == 1U);
    if (lines.size() != 1U) return;
    CHECK(hook_pc_test::RequireStr(lines[0], "event") == "pre_compact");
    CHECK(hook_pc_test::RequireStr(lines[0], "trigger") == "proactive");
    CHECK(hook_pc_test::RequireStr(lines[0], "session_id") ==
          env.C().Snapshot().session_id);
    CHECK_FALSE(hook_pc_test::RequireStr(lines[0], "turn_id").empty());
    CHECK(hook_pc_test::RequireStr(lines[0], "model") == "mock-model");
    CHECK(hook_pc_test::RequireStr(lines[0], "execution_policy") ==
          "full_access");

    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), reqs_before);
    CHECK_FALSE(instrs.empty());
    if (instrs.empty()) return;
    CHECK(instrs.back().find("RETENTION_RULE_PROACTIVE") != std::string::npos);
  }

  SUBCASE("reactive overflow maps to trigger overflow and recovers") {
    hook_pc_test::Env env;
    const std::string in_file = env.root.Path() + "/overflow-stdin.jsonl";
    env.WriteUserHooks({hook_pc_test::CaptureHookJson(
        "pc-overflow", env.root.Path(), "pc_ov.sh", in_file,
        hook_pc_test::ContextStdout("RETENTION_RULE_OVERFLOW"), "overflow")});

    env.Open(
        {.turns = {TextTurn("ans 1"), TextTurn("ans 2"),
                   ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                   TextTurn("OVERFLOW_SUM"), TextTurn("recovered")},
         .models = {{.id = "mock-model",
                     .provider = "mock",
                     .context_window = 128000}}});
    REQUIRE(PromptSync(env.loop, env.C(), "req 1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "req 2").has_value());
    const std::size_t reqs_before =
        env.models->Inference().RecordedRequests().size();

    REQUIRE(PromptSync(env.loop, env.C(), "go overflow").has_value());
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    REQUIRE(Boundaries(env.C().Snapshot()).size() == 1U);
    if (Boundaries(env.C().Snapshot()).empty()) return;
    CHECK(Boundaries(env.C().Snapshot())[0].summary.find("OVERFLOW_SUM") !=
          std::string::npos);

    const auto lines = hook_pc_test::ReadJsonLines(in_file);
    REQUIRE(lines.size() == 1U);
    if (lines.size() != 1U) return;
    CHECK(hook_pc_test::RequireStr(lines[0], "trigger") == "overflow");

    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), reqs_before);
    CHECK_FALSE(instrs.empty());
    if (instrs.empty()) return;
    CHECK(instrs.back().find("RETENTION_RULE_OVERFLOW") != std::string::npos);
  }
}

TEST_CASE(
    "HookPreCompact: matcher filtering, sequential user-project order, and "
    "operator instructions ordering") {
  using namespace pike::session;

  SUBCASE(
      "manual matcher vs proactive vs regex and operator instructions "
      "ordering across compact commands") {
    hook_pc_test::Env env;
    const std::string in_manual = env.root.Path() + "/m.jsonl";
    const std::string in_pro = env.root.Path() + "/p.jsonl";
    const std::string in_re = env.root.Path() + "/r.jsonl";
    env.WriteUserHooks({
        hook_pc_test::CaptureHookJson(
            "m-only", env.root.Path(), "m.sh", in_manual,
            hook_pc_test::ContextStdout("ONLY_MANUAL_CTX"), "manual"),
        hook_pc_test::CaptureHookJson(
            "p-only", env.root.Path(), "p.sh", in_pro,
            hook_pc_test::ContextStdout("ONLY_PROACTIVE_CTX"), "proactive"),
        hook_pc_test::CaptureHookJson(
            "re-mo", env.root.Path(), "r.sh", in_re,
            hook_pc_test::ContextStdout("REGEX_MO_CTX"), "^(manual|overflow)$"),
    });
    env.Open(
        {.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("S1"),
                   TextTurn("a3"), TextTurn("S2"), TextTurn("a4"),
                   TextTurn("a5"), TextTurn("S3"), TextTurn("final reply")}});

    // 1. Manual /compact without operator instructions (no hooks match
    // proactive). Also verify normal post-compact turn keeps frozen genesis.
    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
    const auto genesis_frozen =
        hook_pc_test::GenesisRecords(env.C().Snapshot());
    REQUIRE(genesis_frozen.size() == 1U);
    if (genesis_frozen.size() != 1U) return;

    std::size_t req0 = env.models->Inference().RecordedRequests().size();
    const auto fin1 = env.CompactWait(CompactSession{});
    CHECK(fin1.success);
    CHECK_FALSE(Boundaries(env.C().Snapshot()).empty());
    CHECK(hook_pc_test::GenesisRecords(env.C().Snapshot()) == genesis_frozen);

    CHECK(hook_pc_test::ReadJsonLines(in_manual).size() == 1U);
    CHECK(hook_pc_test::ReadJsonLines(in_pro).empty());
    CHECK(hook_pc_test::ReadJsonLines(in_re).size() == 1U);
    {
      const auto instrs = hook_pc_test::SummaryCustomInstructions(
          env.models->Inference().RecordedRequests(), req0);
      CHECK_FALSE(instrs.empty());
      if (!instrs.empty()) {
        const std::string& s = instrs.back();
        CHECK(s.find("ONLY_MANUAL_CTX") != std::string::npos);
        CHECK(s.find("REGEX_MO_CTX") != std::string::npos);
        CHECK(s.find("ONLY_PROACTIVE_CTX") == std::string::npos);
      }
    }

    // 2. CompactSession with operator instructions -> operator text first.
    REQUIRE(PromptSync(env.loop, env.C(), "r3").has_value());
    req0 = env.models->Inference().RecordedRequests().size();
    const auto fin2 =
        env.CompactWait(CompactSession{.instructions = "KEEP_ONLY_FOO"});
    CHECK(fin2.success);
    {
      const auto instrs = hook_pc_test::SummaryCustomInstructions(
          env.models->Inference().RecordedRequests(), req0);
      CHECK_FALSE(instrs.empty());
      if (!instrs.empty()) {
        const std::string& s = instrs.back();
        const std::size_t op = s.find("KEEP_ONLY_FOO");
        const std::size_t hc = s.find("ONLY_MANUAL_CTX");
        REQUIRE(op != std::string::npos);
        REQUIRE(hc != std::string::npos);
        CHECK(op < hc);
        CHECK(s.find("Additional focus") == std::string::npos);
      }
    }

    // 3. Built-in `/compact <instructions>` via SubmitPrompt -> operator first.
    REQUIRE(PromptSync(env.loop, env.C(), "r4").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r5").has_value());
    req0 = env.models->Inference().RecordedRequests().size();
    std::optional<CompactionFinished> fin3;
    auto sub3 = OnPatch<CompactionFinished>(
        env.C(), [&](const CompactionFinished& f) { fin3 = f; });
    REQUIRE(env.C()
                .Submit(SubmitPrompt{.prompt = "/compact KEEP_SLASH_BAR"})
                .has_value());
    REQUIRE(PumpUntil(env.loop, [&] { return fin3.has_value(); }, 15s));
    CHECK(fin3.has_value());
    if (fin3.has_value()) CHECK(fin3->success);
    {
      const auto instrs = hook_pc_test::SummaryCustomInstructions(
          env.models->Inference().RecordedRequests(), req0);
      CHECK_FALSE(instrs.empty());
      if (!instrs.empty()) {
        const std::string& s = instrs.back();
        const std::size_t op = s.find("KEEP_SLASH_BAR");
        const std::size_t hc = s.find("ONLY_MANUAL_CTX");
        REQUIRE(op != std::string::npos);
        REQUIRE(hc != std::string::npos);
        CHECK(op < hc);
      }
    }

    // Genesis stays frozen and normal model turn system prompt is untouched.
    CHECK(hook_pc_test::GenesisRecords(env.C().Snapshot()) == genesis_frozen);
    const std::size_t before_normal_turn =
        env.models->Inference().RecordedRequests().size();
    REQUIRE(PromptSync(env.loop, env.C(), "after compacts").has_value());
    const auto reqs_after = env.models->Inference().RecordedRequests();
    REQUIRE(reqs_after.size() > before_normal_turn);
    if (reqs_after.size() > before_normal_turn) {
      CHECK(reqs_after.back().system == genesis_frozen[0].frozen_system_prompt);
    }
  }

  SUBCASE("proactive excludes manual-only and regex ^(manual|overflow)$") {
    hook_pc_test::Env env;
    const std::string in_manual = env.root.Path() + "/m2.jsonl";
    const std::string in_pro = env.root.Path() + "/p2.jsonl";
    const std::string in_re = env.root.Path() + "/r2.jsonl";
    env.WriteUserHooks({
        hook_pc_test::CaptureHookJson(
            "m-only", env.root.Path(), "m2.sh", in_manual,
            hook_pc_test::ContextStdout("ONLY_MANUAL_CTX"), "manual"),
        hook_pc_test::CaptureHookJson(
            "p-only", env.root.Path(), "p2.sh", in_pro,
            hook_pc_test::ContextStdout("ONLY_PROACTIVE_CTX"), "proactive"),
        hook_pc_test::CaptureHookJson(
            "re-mo", env.root.Path(), "r2.sh", in_re,
            hook_pc_test::ContextStdout("REGEX_MO_CTX"), "^(manual|overflow)$"),
    });
    env.Open({.turns = {UsageTurn("r1", {.input = 5000,
                                         .output = 1000,
                                         .cache_read = 79000,
                                         .total_tokens = 85000}),
                        TextTurn("PSUM"), TextTurn("after")},
              .models = {{.id = "mock-model",
                          .provider = "mock",
                          .context_window = 100000}}},
             {}, true, /*keep_recent_tokens=*/1, /*reserve_tokens=*/16000);
    REQUIRE(PromptSync(env.loop, env.C(), "t1").has_value());
    const std::size_t req0 = env.models->Inference().RecordedRequests().size();
    REQUIRE(PromptSync(env.loop, env.C(), "t2").has_value());

    CHECK(hook_pc_test::ReadJsonLines(in_manual).empty());
    CHECK(hook_pc_test::ReadJsonLines(in_re).empty());
    const auto plines = hook_pc_test::ReadJsonLines(in_pro);
    REQUIRE(plines.size() == 1U);
    if (!plines.empty()) {
      CHECK(hook_pc_test::RequireStr(plines[0], "trigger") == "proactive");
    }
    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), req0);
    CHECK_FALSE(instrs.empty());
    if (!instrs.empty()) {
      CHECK(instrs.back().find("ONLY_PROACTIVE_CTX") != std::string::npos);
      CHECK(instrs.back().find("ONLY_MANUAL_CTX") == std::string::npos);
      CHECK(instrs.back().find("REGEX_MO_CTX") == std::string::npos);
    }
  }

  SUBCASE("user hooks run sequentially before trusted project hooks") {
    hook_pc_test::Env env;
    const std::string root = env.root.Path();
    const std::string order_file = root + "/order.log";

    auto tagged = [&](std::string_view tag, std::string_view ctx) {
      const std::string in_path = root + "/" + std::string{tag} + ".jsonl";
      const std::string out_json = hook_pc_test::ContextStdout(ctx);
      const std::string script = hook_pc_test::WriteShScript(
          root, std::string{tag} + ".sh",
          "cat >> '" + in_path + "'\n" + "printf '%s\\n' '" + std::string{tag} +
              "' >> '" + order_file + "'\n" + "printf '%s' '" + out_json +
              "'\n");
      return hook_pc_test::HookJson(tag, script, "manual");
    };
    env.WriteUserHooks(
        {tagged("U1", "USER_CTX_A"), tagged("U2", "USER_CTX_B")});
    env.WriteProjectHooks({tagged("P1", "PROJECT_CTX_C")});
    env.Open({.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("USUM")}}, {},
             /*project_trusted=*/true);

    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
    const std::size_t req0 = env.models->Inference().RecordedRequests().size();
    const auto fin = env.CompactWait(CompactSession{});
    CHECK(fin.success);

    const auto order = hook_pc_test::ReadLines(order_file);
    const std::vector<std::string> expected_order{"U1", "U2", "P1"};
    CHECK(order == expected_order);

    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), req0);
    CHECK_FALSE(instrs.empty());
    if (!instrs.empty()) {
      const std::string& s = instrs.back();
      const std::size_t pa = s.find("USER_CTX_A");
      const std::size_t pb = s.find("USER_CTX_B");
      const std::size_t pc = s.find("PROJECT_CTX_C");
      REQUIRE(pa != std::string::npos);
      REQUIRE(pb != std::string::npos);
      REQUIRE(pc != std::string::npos);
      CHECK(pa < pb);
      CHECK(pb < pc);
    }
  }
}

TEST_CASE(
    "HookPreCompact: never blocks compaction on deny, exit 2, or hook error") {
  using namespace pike::session;

  struct NonBlockingCase {
    std::string name;
    std::string script_body;
    std::string extra_fields_json{};
    bool expect_failed_status{false};
    std::string warning_needle{};
  };
  const std::vector<NonBlockingCase> cases{
      {.name = "json_deny",
       .script_body =
           "printf '%s' '{\"decision\":\"deny\",\"reason\":\"please do "
           "not compact\"}'\n",
       .warning_needle = "please do not compact"},
      {.name = "json_deny_with_ctx",
       .script_body = "printf '%s' '{\"decision\":\"deny\",\"reason\":\"stop\","
                      "\"additional_context\":\"CTX_FROM_DENIED_HOOK\"}'\n",
       .warning_needle = "deny is not supported"},
      {.name = "exit2_stderr",
       .script_body = "echo 'exit2 compact block' >&2\nexit 2\n",
       .warning_needle = "exit2 compact block"},
      {.name = "exit1_warn",
       .script_body = "echo 'hook exploded' >&2\nexit 1\n",
       .expect_failed_status = true,
       .warning_needle = "hook exited with code 1"},
      {.name = "invalid_json_warn",
       .script_body = "printf 'this is not json'\n",
       .expect_failed_status = true,
       .warning_needle = "invalid hook stdout"},
      {.name = "on_error_deny_downgraded",
       .script_body = "echo 'on error deny still open' >&2\nexit 1\n",
       .extra_fields_json = "{\"on_error\":\"deny\"}",
       .expect_failed_status = true,
       .warning_needle = "hook exited with code 1"},
  };

  for (const auto& c : cases) {
    CAPTURE(c.name);
    hook_pc_test::Env env;
    const std::string script = hook_pc_test::WriteShScript(
        env.root.Path(), c.name + ".sh", c.script_body);
    env.WriteUserHooks({hook_pc_test::HookJson("guard-" + c.name, script,
                                               "manual", c.extra_fields_json)});
    env.Open({.turns = {TextTurn("a1"), TextTurn("a2"),
                        TextTurn("SUM_AFTER_GUARD_" + c.name)}});

    std::vector<HookCompleted> completed;
    auto sub = OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& hc) { completed.push_back(hc); });

    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
    const std::size_t boundaries_before = Boundaries(env.C().Snapshot()).size();
    const std::size_t req0 = env.models->Inference().RecordedRequests().size();

    const auto fin = env.CompactWait(CompactSession{});
    CHECK(fin.success);
    CHECK_FALSE(fin.aborted);
    CHECK(Boundaries(env.C().Snapshot()).size() == boundaries_before + 1U);

    REQUIRE(completed.size() == 1U);
    if (completed.size() != 1U) continue;
    CHECK(completed[0].event == "pre_compact");
    CHECK(completed[0].status ==
          (c.expect_failed_status ? "failed" : "completed"));
    CHECK_FALSE(completed[0].status == "blocked");
    CHECK(hook_pc_test::HasEntry(completed[0].entries, "warning",
                                 c.warning_needle));
    CHECK_FALSE(hook_pc_test::AnyEntryKind(completed[0].entries, "error"));
    CHECK_FALSE(hook_pc_test::AnyEntryKind(completed[0].entries, "feedback"));

    if (c.name == "on_error_deny_downgraded") {
      const auto& diags = env.C().Snapshot().resources.diagnostics;
      CHECK(std::ranges::any_of(diags, [](const auto& d) {
        return d.scope == "hooks" &&
               d.message.find("downgraded to 'warn'") != std::string::npos;
      }));
    }

    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), req0);
    for (const auto& s : instrs) {
      CHECK(s.find("CTX_FROM_DENIED_HOOK") == std::string::npos);
      CHECK(s.find("please do not compact") == std::string::npos);
    }
  }

  SUBCASE("reactive overflow recovery still completes under deny hook") {
    hook_pc_test::Env env;
    const std::string script = hook_pc_test::WriteShScript(
        env.root.Path(), "ov_deny.sh",
        "printf '%s' '{\"decision\":\"deny\",\"reason\":\"never block "
        "overflow\"}'\n");
    env.WriteUserHooks({hook_pc_test::HookJson("ov-deny", script, "overflow")});
    env.Open(
        {.turns = {TextTurn("a1"), TextTurn("a2"),
                   ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                   TextTurn("RECOVERY_SUM"), TextTurn("recovered ok")}});
    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());

    REQUIRE(PromptSync(env.loop, env.C(), "trigger overflow").has_value());
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(Boundaries(env.C().Snapshot()).size() == 1U);
  }
}

TEST_CASE(
    "HookPreCompact: Interrupt cancels in-flight pre_compact hook process "
    "group and aborts compaction cleanly") {
  using namespace pike::session;
  hook_pc_test::Env env;
  const std::string root = env.root.Path();
  const std::string started_marker = root + "/hook-started";
  const std::string finished_marker = root + "/hook-finished";
  const std::string grandchild_marker = root + "/grandchild-survived";

  const std::string script = hook_pc_test::WriteShScript(
      root, "pc_slow.sh",
      "touch '" + started_marker + "'\n" + "( sleep 1; touch '" +
          grandchild_marker + "' ) &\n" + "sleep 30\n" + "touch '" +
          finished_marker + "'\n" +
          "printf '%s' '{\"additional_context\":\"NEVER_APPLIES\"}'\n");
  env.WriteUserHooks({hook_pc_test::HookJson("pc-slow", script, "manual",
                                             "{\"timeout_ms\":60000}")});

  env.Open({.turns = {TextTurn("a1"), TextTurn("a2"),
                      TextTurn("SHOULD_NOT_SUMMARIZE")}});
  std::vector<CompactionFinished> fins;
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto sub_f = OnPatch<CompactionFinished>(
      env.C(), [&](const CompactionFinished& f) { fins.push_back(f); });
  auto sub_s = OnPatch<HookStarted>(
      env.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto sub_c = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& c) { completed.push_back(c); });

  REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
  const std::size_t req_before_compact =
      env.models->Inference().RecordedRequests().size();

  REQUIRE(env.C().Submit(CompactSession{}).has_value());
  REQUIRE(PumpUntil(
      env.loop, [&] { return hook_pc_test::FileExists(started_marker); }, 5s));
  if (!hook_pc_test::FileExists(started_marker)) return;
  CHECK(env.C().HasActiveWork());

  const auto t0 = std::chrono::steady_clock::now();
  REQUIRE(env.C().Submit(InterruptRun{}).has_value());
  const bool idle =
      PumpUntil(env.loop, [&] { return !env.C().HasActiveWork(); }, 5s);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
  CHECK(idle);
  CHECK(elapsed_ms < 5000);

  REQUIRE(fins.size() == 1U);
  if (fins.size() == 1U) {
    CHECK(fins[0].aborted);
    CHECK_FALSE(fins[0].success);
  }
  CHECK(Boundaries(env.C().Snapshot()).empty());
  CHECK(hook_pc_test::CountSummaryRequests(
            env.models->Inference().RecordedRequests(), req_before_compact) ==
        0U);

  // Prove the whole process group (including the grandchild) was terminated
  // well before either the 1s grandchild timer or 30s parent sleep expired.
  hook_pc_test::PumpFor(env.loop, 1300ms);
  CHECK_FALSE(hook_pc_test::FileExists(finished_marker));
  CHECK_FALSE(hook_pc_test::FileExists(grandchild_marker));

  REQUIRE(started.size() == 1U);
  REQUIRE(completed.size() == 1U);
  if (started.size() == 1U && completed.size() == 1U) {
    CHECK(completed[0].hook_run_id == started[0].hook_run_id);
    CHECK(completed[0].status == "failed");
  }

  SUBCASE(
      "interrupt during PromptRun overflow compaction cancels via run "
      "cancel token and aborts prompt run") {
    hook_pc_test::Env env2;
    const std::string root2 = env2.root.Path();
    const std::string started2 = root2 + "/started2";
    const std::string script2 = hook_pc_test::WriteShScript(
        root2, "pc_slow2.sh", "touch '" + started2 + "'\nsleep 30\n");
    env2.WriteUserHooks({hook_pc_test::HookJson("pc-slow2", script2, "overflow",
                                                "{\"timeout_ms\":60000}")});
    env2.Open(
        {.turns = {TextTurn("x1"), TextTurn("x2"),
                   ErrorTurn(ErrorCode::kContextLengthExceeded, "too long")}});

    std::optional<RunFinished> fin;
    auto sub = OnPatch<RunFinished>(env2.C(),
                                    [&](const RunFinished& rf) { fin = rf; });
    REQUIRE(PromptSync(env2.loop, env2.C(), "q1").has_value());
    REQUIRE(PromptSync(env2.loop, env2.C(), "q2").has_value());

    REQUIRE(
        env2.C().Submit(SubmitPrompt{.prompt = "overflow please"}).has_value());
    REQUIRE(PumpUntil(
        env2.loop, [&] { return hook_pc_test::FileExists(started2); }, 5s));
    if (!hook_pc_test::FileExists(started2)) return;
    REQUIRE(env2.C().Submit(InterruptRun{}).has_value());
    REQUIRE(PumpUntil(env2.loop, [&] { return fin.has_value(); }, 5s));
    if (!fin.has_value()) return;
    CHECK(fin->outcome == RunOutcome::kAborted);
    CHECK(env2.C().Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(Boundaries(env2.C().Snapshot()).empty());
    CHECK(PumpUntil(env2.loop, [&] { return !env2.C().HasActiveWork(); }, 5s));
  }
}

TEST_CASE(
    "HookPreCompact: HookStarted/HookCompleted Read Model projection, status "
    "lifecycle, and user-only system_message") {
  using namespace pike::session;
  hook_pc_test::Env env;
  const std::string in_file = env.root.Path() + "/rm-stdin.jsonl";
  env.WriteUserHooks({hook_pc_test::CaptureHookJson(
      "pc-rm", env.root.Path(), "pc_rm.sh", in_file,
      hook_pc_test::ContextStdout("CTX_RM_RULE", "USER_ONLY_COMPACT_NOTE"),
      "manual", "{\"status_message\":\"Building summary guide\"}")});

  env.Open({.turns = {TextTurn("a1"), TextTurn("a2"),
                      ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                      TextTurn("OV_SUM"), TextTurn("recovered"), TextTurn("t3"),
                      TextTurn("t4"), TextTurn("MAN_SUM"), TextTurn("SPARE1"),
                      TextTurn("SPARE2")},
            .models = {{.id = "mock-model",
                        .provider = "mock",
                        .context_window = 128000}}});

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto sub_s = OnPatch<HookStarted>(
      env.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto sub_c = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& c) { completed.push_back(c); });
  StreamRecorder rec{env.C()};

  // Overflow compaction trigger does not match matcher "manual": zero hook
  // subprocesses and zero HookStarted/HookCompleted patches.
  REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
  const std::size_t req0 = env.models->Inference().RecordedRequests().size();
  REQUIRE(PromptSync(env.loop, env.C(), "overflow now").has_value());
  CHECK(started.empty());
  CHECK(completed.empty());
  CHECK(hook_pc_test::ReadJsonLines(in_file).empty());
  CHECK(hook_pc_test::SummaryCustomInstructions(
            env.models->Inference().RecordedRequests(), req0)
            .empty());

  // Manual /compact matches -> running then completed patches for the run.
  REQUIRE(PromptSync(env.loop, env.C(), "r3").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "r4").has_value());
  const std::size_t req1 = env.models->Inference().RecordedRequests().size();
  const auto fin = env.CompactWait(CompactSession{});
  CHECK(fin.success);
  VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());

  REQUIRE(started.size() == 1U);
  REQUIRE(completed.size() == 1U);
  if (started.size() != 1U || completed.size() != 1U) return;
  CHECK(started[0].event == "pre_compact");
  CHECK(started[0].status == "running");
  CHECK(started[0].name == "pc-rm");
  CHECK(started[0].source == "user");
  CHECK(started[0].tool_call_id.empty());
  CHECK(started[0].status_message == "Building summary guide");

  CHECK(completed[0].hook_run_id == started[0].hook_run_id);
  CHECK(completed[0].event == "pre_compact");
  CHECK(completed[0].status == "completed");
  CHECK(hook_pc_test::HasEntry(completed[0].entries, "context", "CTX_RM_RULE"));
  CHECK(hook_pc_test::HasEntry(completed[0].entries, "system_message",
                               "USER_ONLY_COMPACT_NOTE"));

  const auto instrs = hook_pc_test::SummaryCustomInstructions(
      env.models->Inference().RecordedRequests(), req1);
  CHECK_FALSE(instrs.empty());
  if (!instrs.empty()) {
    CHECK(instrs.back().find("CTX_RM_RULE") != std::string::npos);
    CHECK(instrs.back().find("USER_ONLY_COMPACT_NOTE") == std::string::npos);
  }
}

TEST_CASE(
    "HookPreCompact: budgets additional_context via Output Spill and honors "
    "limit 0") {
  using namespace pike::session;
  hook_pc_test::Env env;
  const std::string in_a = env.root.Path() + "/spill-a.jsonl";
  const std::string in_b = env.root.Path() + "/spill-b.jsonl";
  const std::string huge_ctx(20000, 'A');
  const std::string verbatim_ctx = "NOSPILL_" + std::string(400, 'B');

  env.WriteUserHooks({
      hook_pc_test::CaptureHookJson(
          "spill-budgeted", env.root.Path(), "spill_a.sh", in_a,
          hook_pc_test::ContextStdout(huge_ctx), "manual",
          "{\"additional_context_limit\":60}"),
      hook_pc_test::CaptureHookJson(
          "spill-disabled", env.root.Path(), "spill_b.sh", in_b,
          hook_pc_test::ContextStdout(verbatim_ctx), "manual",
          "{\"additional_context_limit\":0}"),
  });
  env.Open({.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("SUM_SPILL")}});

  REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
  const std::size_t req0 = env.models->Inference().RecordedRequests().size();
  const auto fin = env.CompactWait(CompactSession{});
  CHECK(fin.success);

  const auto instrs = hook_pc_test::SummaryCustomInstructions(
      env.models->Inference().RecordedRequests(), req0);
  CHECK_FALSE(instrs.empty());
  if (instrs.empty()) return;
  const std::string& s = instrs.back();
  CHECK(s.find(verbatim_ctx) != std::string::npos);
  CHECK(s.find(std::string(500, 'A')) == std::string::npos);

  // Spill marker carries recovery path to file holding the FULL verbatim text.
  const std::string path_key = "bytes omitted; full output in ";
  const std::size_t p0 = s.find(path_key);
  REQUIRE(p0 != std::string::npos);
  if (p0 == std::string::npos) return;
  const std::size_t p1 = s.find("] ...", p0 + path_key.size());
  REQUIRE(p1 != std::string::npos);
  if (p1 == std::string::npos) return;
  const std::string spill_path =
      s.substr(p0 + path_key.size(), p1 - (p0 + path_key.size()));
  CHECK(spill_path.find(env.root.Path()) == 0U);
  CHECK(ReadFileOrEmpty(spill_path) == huge_ctx);
}

TEST_CASE(
    "HookPreCompact: async hooks run fire-and-forget without injecting "
    "context, and PIKE_HOOK_DEPTH skips hooks") {
  using namespace pike::session;

  SUBCASE("async hook context is not appended to custom instructions") {
    hook_pc_test::Env env;
    const std::string in_sync = env.root.Path() + "/sync-in.jsonl";
    const std::string async_marker = env.root.Path() + "/async-ran";
    const std::string async_script = hook_pc_test::WriteShScript(
        env.root.Path(), "pc_async.sh",
        "touch '" + async_marker +
            "'\n"
            "printf '%s' '{\"additional_context\":\"ASYNC_CTX_IGNORED\"}'\n");

    env.WriteUserHooks({
        hook_pc_test::CaptureHookJson(
            "pc-sync", env.root.Path(), "pc_sync.sh", in_sync,
            hook_pc_test::ContextStdout("SYNC_CTX_OK"), "manual"),
        hook_pc_test::HookJson("pc-async", async_script, "manual",
                               "{\"async\":true}"),
    });
    env.Open({.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("SUM_A")}});
    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
    const std::size_t req0 = env.models->Inference().RecordedRequests().size();

    const auto fin = env.CompactWait(CompactSession{});
    CHECK(fin.success);
    CHECK(PumpUntil(
        env.loop, [&] { return hook_pc_test::FileExists(async_marker); }, 5s));
    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), req0);
    CHECK_FALSE(instrs.empty());
    if (!instrs.empty()) {
      CHECK(instrs.back().find("SYNC_CTX_OK") != std::string::npos);
      CHECK(instrs.back().find("ASYNC_CTX_IGNORED") == std::string::npos);
    }
  }

  SUBCASE("PIKE_HOOK_DEPTH >= 1 skips pre_compact hooks cleanly") {
    hook_pc_test::Env env;
    const std::string in_file = env.root.Path() + "/depth-in.jsonl";
    env.WriteUserHooks({hook_pc_test::CaptureHookJson(
        "pc-depth", env.root.Path(), "pc_depth.sh", in_file,
        hook_pc_test::ContextStdout("DEPTH_CTX_SHOULD_NOT_RUN"), "manual")});
    env.Open({.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("SUM_D")}});

    ScopedEnv depth{"PIKE_HOOK_DEPTH", "1"};
    std::vector<HookStarted> started;
    auto sub = OnPatch<HookStarted>(
        env.C(), [&](const HookStarted& s) { started.push_back(s); });

    REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
    REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
    const std::size_t req0 = env.models->Inference().RecordedRequests().size();
    const auto fin = env.CompactWait(CompactSession{});
    CHECK(fin.success);
    CHECK(Boundaries(env.C().Snapshot()).size() == 1U);
    CHECK(started.empty());
    CHECK(hook_pc_test::ReadJsonLines(in_file).empty());
    const auto instrs = hook_pc_test::SummaryCustomInstructions(
        env.models->Inference().RecordedRequests(), req0);
    CHECK(instrs.empty());
  }
}

TEST_CASE(
    "HookPreCompact: applies sandbox defaults, Execution Policy writable "
    "roots, and live preset label") {
  using namespace pike::session;
  using pike::tools::ExecutionPolicy;
  hook_pc_test::Env env;
  const std::string extra_dir = env.root.Path() + "/extra_rw";
  CreateDirectories(extra_dir);
  const std::string in_file = extra_dir + "/sb-in.jsonl";
  const std::string out_file = extra_dir + "/sb-out.json";
  WriteFile(out_file, hook_pc_test::ContextStdout("SANDBOX_CTX_OK"));

  const std::string script =
      hook_pc_test::WriteShScript(env.root.Path(), "pc_sb.sh",
                                  "echo ok > \"$EXTRA_DIR/probe.txt\"\n"
                                  "cat >> \"$HOOK_IN\"\n"
                                  "cat \"$HOOK_OUT\"\n");
  const std::string hook_entry = hook_pc_test::HookJson(
      "pc-sandbox", script, "manual", "",
      {{"EXTRA_DIR", extra_dir}, {"HOOK_IN", in_file}, {"HOOK_OUT", out_file}});
  WriteFileWithParents(env.cdir + "/hooks.json",
                       "{\"sandbox\":{\"enabled\":true,\"allow_tmp\":false},"
                       "\"hooks\":{\"pre_compact\":[" +
                           hook_entry + "]}}");

  SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
  cfg.execution_policy = ExecutionPolicy::FullAccess({extra_dir});
  env.Open({.turns = {TextTurn("a1"), TextTurn("a2"), TextTurn("SUM_SB")}},
           std::move(cfg));
  // Switch to a different policy preset keeping the same extra writable root
  // to verify pre_compact reads live policy settings per run.
  REQUIRE(env.C()
              .Submit(SetExecutionPolicy{
                  .policy = ExecutionPolicy::ApprovalRequired({extra_dir})})
              .has_value());

  REQUIRE(PromptSync(env.loop, env.C(), "r1").has_value());
  REQUIRE(PromptSync(env.loop, env.C(), "r2").has_value());
  const std::size_t req0 = env.models->Inference().RecordedRequests().size();
  const auto fin = env.CompactWait(CompactSession{});
  CHECK(fin.success);

  CHECK(hook_pc_test::ReadFileOrEmpty(extra_dir + "/probe.txt") == "ok\n");
  const auto lines = hook_pc_test::ReadJsonLines(in_file);
  REQUIRE(lines.size() == 1U);
  if (lines.empty()) return;
  CHECK(hook_pc_test::RequireStr(lines[0], "execution_policy") ==
        "approval_required");

  const auto instrs = hook_pc_test::SummaryCustomInstructions(
      env.models->Inference().RecordedRequests(), req0);
  CHECK_FALSE(instrs.empty());
  if (!instrs.empty()) {
    CHECK(instrs.back().find("SANDBOX_CTX_OK") != std::string::npos);
  }
}

TEST_CASE(
    "HookPreCompact: SessionChannel /compact appends hook context after "
    "operator instructions via public seam") {
  using namespace pike::session;
  using pike::frontend::SessionChannel;
  using pike::frontend::SessionSpec;

  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  CreateDirectories(ws);
  CreateDirectories(agent);
  CreateDirectories(sse_dir);

  WriteFileWithParents(
      agent + "/config.json",
      "{\"compaction\":{\"enabled\":true,\"keep_recent_tokens\":7}}");
  const std::string in_file = dir.Path() + "/ch-hook-in.jsonl";
  const std::string script = hook_pc_test::WriteShScript(
      dir.Path(), "ch_pc.sh", "cat >> \"$HOOK_IN\"\ncat \"$HOOK_OUT\"\n");

  const std::string out_file = dir.Path() + "/ch-hook-out.json";
  WriteFile(out_file, hook_pc_test::ContextStdout("CH_SESSION_HOOK_CTX"));
  WriteFileWithParents(
      agent + "/hooks.json",
      EventHooksBody("pre_compact",
                     {hook_pc_test::HookJson(
                         "ch-pc", script, "manual", "",
                         {{"HOOK_IN", in_file}, {"HOOK_OUT", out_file}})}));

  const std::vector<std::string> turns{sse::ChatTurn("ch ans 1"),
                                       sse::ChatTurn("ch ans 2"),
                                       sse::ChatTurn("CH_SUMMARY_TEXT")};
  sse::WriteTurns(sse_dir, turns);

  MockProviderEnvironment env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  ScopedEnv home_env{"HOME", dir.Path() + "/home"};
  ScopedEnv depth_env{"PIKE_HOOK_DEPTH", std::nullopt};

  SessionChannel::Options opts{};
  opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
  opts.spec.session_id = "ch-pc-session";
  opts.spec.cwd = ws;
  opts.spec.config_dir = agent;
  opts.spec.no_mcp = true;

  auto ch_res = SessionChannel::Open(std::move(opts));
  REQUIRE(ch_res.has_value());
  if (!ch_res.has_value()) return;
  auto ch = std::move(*ch_res);

  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "one"})
              .has_value());
  REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch, SubmitPrompt{.prompt = "two"})
              .has_value());
  const auto genesis_before = hook_pc_test::GenesisRecords(ch->Snapshot());
  const std::size_t req0 = ch->Models().Inference().RecordedRequests().size();

  REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
              ch->Loop(), *ch,
              SessionCommand{SubmitPrompt{.prompt = "/compact KEEP_CH_OP"}},
              std::chrono::seconds{15})
              .has_value());

  const auto lines = hook_pc_test::ReadJsonLines(in_file);
  REQUIRE(lines.size() == 1U);
  if (!lines.empty()) {
    CHECK(hook_pc_test::RequireStr(lines[0], "event") == "pre_compact");
    CHECK(hook_pc_test::RequireStr(lines[0], "trigger") == "manual");
    CHECK_FALSE(hook_pc_test::RequireStr(lines[0], "session_id").empty());
    CHECK_FALSE(hook_pc_test::RequireStr(lines[0], "turn_id").empty());
    const auto* loc = lines[0].Find("session_locator");
    REQUIRE(loc != nullptr);
    if (loc != nullptr) {
      const bool null_or_str = loc->IsNull() || loc->IsString();
      CHECK(null_or_str);
    }
  }

  const auto instrs = hook_pc_test::SummaryCustomInstructions(
      ch->Models().Inference().RecordedRequests(), req0);
  CHECK_FALSE(instrs.empty());
  if (!instrs.empty()) {
    const std::size_t op = instrs.back().find("KEEP_CH_OP");
    const std::size_t hc = instrs.back().find("CH_SESSION_HOOK_CTX");
    REQUIRE(op != std::string::npos);
    REQUIRE(hc != std::string::npos);
    CHECK(op < hc);
  }
  CHECK(hook_pc_test::GenesisRecords(ch->Snapshot()) == genesis_before);
}

}  // namespace hook_pc_test
