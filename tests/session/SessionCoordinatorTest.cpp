#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"

#include <unistd.h>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;
using namespace pike::tools;
using namespace std::chrono_literals;

void WaitIdle(EventLoop& loop, SessionCoordinator& c) {
  if (!c.HasActiveWork()) return;
  const OpId done = loop.CreateOp();
  auto sub = c.Subscribe([&](const ReadModelEvent&) {
    if (!c.HasActiveWork()) loop.Complete(done);
  });
  if (!c.HasActiveWork()) loop.Complete(done);
  (void)loop.RunUntil(done, EventLoop::Now() + 2s);
}

std::optional<RunFinished> RunCapture(EventLoop& loop, SessionCoordinator& c,
                                      std::string prompt, Status* out = {}) {
  std::optional<RunFinished> fin;
  auto sub = OnPatch<RunFinished>(c, [&](const RunFinished& rf) { fin = rf; });
  Status res = PromptSync(loop, c, std::move(prompt));
  sub.Reset();
  if (out) *out = std::move(res);
  return fin;
}

}  // namespace

TEST_CASE("SessionCoordinator: patches, interrupts, and shared runtime") {
  SUBCASE("patches replay operator shell output and session close") {
    SessionHarness h{
        {.turns = {ToolTurn({BashCall("c1", "echo hi")}), TextTurn("done")}},
        "s-stream"};
    StreamRecorder sub{h.coordinator};
    REQUIRE(h.Prompt("run").has_value());
    REQUIRE(SubmitUserBashAndWait(h.loop, h.coordinator,
                                  RunUserBash{.command = "echo ub"})
                .has_value());
    REQUIRE(h.Submit(CloseSession{}).has_value());
    CHECK(h.Snapshot().status == SessionStatus::kClosed);
    CHECK(sub.Captured().saw_base);
    VerifyPatchesMatchSnapshot(sub, h.Snapshot());
  }

  SUBCASE("Interrupt stops model/bash/user-bash and isolates shared runtime") {
    EventLoop loop;
    TempDir wa, wb;
    ToolPipeline pa{loop, {.workspace_root = wa.Path()}},
        pb{loop, {.workspace_root = wb.Path()}};
    ManualStreamRuntime shared{101};
    auto ca = OpenInMemorySession(loop, shared.Runtime(), pa, "sess-a",
                                  {.model = "mock-model"});
    auto cb = OpenInMemorySession(loop, shared.Runtime(), pb, "sess-b",
                                  {.model = "mock-model"});
    REQUIRE(ca->Submit(SubmitPrompt{"a"}).has_value());
    REQUIRE(cb->Submit(SubmitPrompt{"b"}).has_value());
    const OpId oa = shared.Streams()[0].op, ob = shared.Streams()[1].op;
    REQUIRE(ca->Submit(InterruptRun{}).has_value());
    CHECK(shared.CancelledOps() == std::vector<OpId>{oa});
    CHECK(ca->Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(cb->HasActiveWork());
    shared.CompleteStream(ob, "b survived");
    CHECK(cb->Snapshot().last_outcome == RunOutcome::kCompleted);

    auto srt = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({BashCall("slow", "sleep 20")})}});
    auto slow = OpenInMemorySession(loop, srt, pa, "s-bash-int",
                                    {.user_bash_working_directory = wa.Path()});
    REQUIRE(slow->Submit(SubmitPrompt{"go"}).has_value());
    CHECK(slow->HasActiveWork());
    REQUIRE(slow->Submit(InterruptRun{}).has_value());
    WaitIdle(loop, *slow);
    CHECK_FALSE(slow->HasActiveWork());
    CHECK(slow->Snapshot().last_outcome == RunOutcome::kAborted);

    REQUIRE(slow->Submit(RunUserBash{.command = "sleep 20"}).has_value());
    CHECK(slow->HasActiveWork());
    REQUIRE(slow->Submit(InterruptRun{}).has_value());
    WaitIdle(loop, *slow);
    CHECK_FALSE(slow->HasActiveWork());
  }
}

TEST_CASE("SessionCoordinator: model switch affinity and prompt_cache_scope") {
  EventLoop loop;
  TempDir ws;
  std::vector<std::string> bodies;
  LoopbackHttpServer srv{loop, [&](std::string_view raw) {
                           const auto s = raw.find("\r\n\r\n");
                           bodies.emplace_back(s == std::string_view::npos
                                                   ? raw
                                                   : raw.substr(s + 4));
                           return sse::OpenAiChatReply("ok");
                         }};
  REQUIRE(srv.ok());
  auto http = HttpClient::Create(loop);
  REQUIRE(http.has_value());
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("keeps session affinity when switching models") {
    RuntimeConfig rcfg;
    rcfg.providers["local"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/v1"};
    rcfg.declared_models["local"] = {
        {.id = "model-a", .context_window = 100000},
        {.id = "model-b", .context_window = 200000}};
    rcfg.default_model = "local/model-a";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));
    auto c = OpenInMemorySession(
        loop, models, pipe, "s-router",
        {.model = "local/model-a", .thinking = ThinkingLevel::kHigh});
    REQUIRE(PromptSync(loop, *c, "first").has_value());
    REQUIRE(c->Submit(SwitchModel{.model = "local/model-b"}).has_value());
    REQUIRE(c->CurrentModelInfo().has_value());
    CHECK(c->CurrentModelInfo()->context_window == 200000);
    REQUIRE(PromptSync(loop, *c, "second").has_value());
    REQUIRE(bodies.size() == 2);
    CheckContainsAll(
        bodies[0], {R"("model":"model-a")", R"("prompt_cache_key":"pike-p-)"});
    CHECK(bodies[0].find(R"("prompt_cache_key":"s-router")") ==
          std::string::npos);
    CHECK(bodies[1].find(R"("model":"model-b")") != std::string::npos);
    CHECK_FALSE(c->Submit(SwitchModel{.model = "missing/m"}).has_value());
    CHECK(c->Snapshot().model == "local/model-b");
  }

  SUBCASE("prompt_cache_scope controls prefix, session, and off keys") {
    RuntimeConfig rcfg;
    for (const auto& [name, sc] :
         std::initializer_list<std::pair<const char*, PromptCacheScope>>{
             {"pref", PromptCacheScope::kPrefix},
             {"sess", PromptCacheScope::kSession},
             {"off", PromptCacheScope::kOff}}) {
      rcfg.providers[name] = {
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .base_url = srv.BaseUrl() + "/" + name + "/v1",
          .prompt_cache_scope = sc};
    }
    rcfg.default_model = "pref/m";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));
    auto run = [&](const char* id, const char* sys, const char* m,
                   std::initializer_list<const char*> ps) {
      auto s = OpenInMemorySession(loop, models, pipe, id,
                                   {.system_prompt = sys, .model = m});
      for (const char* p : ps) {
        CAPTURE(id);
        CAPTURE(p);
        REQUIRE(PromptSync(loop, *s, p).has_value());
      }
    };
    run("session-alpha", "Shared system", "pref/m", {"turn 1", "turn 2"});
    run("session-beta", "Shared system", "pref/m", {"fresh"});
    run("session-gamma", "Different system", "pref/m", {"other"});
    run("session-isolated", "Shared system", "sess/m", {"hi"});
    run("session-off", "Shared system", "off/m", {"hi"});
    REQUIRE(bodies.size() == 6);
    auto key = [&](std::size_t i) -> std::optional<std::string> {
      const auto doc = ParseJson(bodies[i]);
      const auto k = doc.GetString("prompt_cache_key");
      return k ? std::optional<std::string>{*k} : std::nullopt;
    };
    const auto k1 = key(0), k2 = key(1), kb = key(2), kg = key(3), ks = key(4),
               ko = key(5);
    REQUIRE(k1.has_value());
    CHECK_FALSE(k1->empty());
    CHECK(k1->size() <= 64);
    CHECK(*k1 != "session-alpha");
    CHECK(k2 == k1);
    CHECK(kb == k1);
    REQUIRE(kg.has_value());
    CHECK(*kg != *k1);
    CHECK(ks == std::optional<std::string>{"session-isolated"});
    CHECK_FALSE(ko.has_value());
  }
}

TEST_CASE(
    "SessionCoordinator: cacheable prefix is stable across working "
    "directories") {
  EventLoop loop;
  TempDir root;
  const std::string repo_a = root.Path() + "/one/repo";
  const std::string repo_b = root.Path() + "/two/repo";
  const std::string cwd_a = repo_a + "/packages/app";
  const std::string cwd_b = repo_b + "/packages/app";
  const std::string config_dir = root.Path() + "/config";
  ScopedEnv home{"HOME", root.Path() + "/home"};
  for (const std::string* repo : {&repo_a, &repo_b}) {
    CreateDirectories(*repo + "/.git");
    CreateDirectories(*repo + "/packages/app");
    WriteFileWithParents(*repo + "/AGENTS.md", "SHARED_PROJECT_RULES\n");
    WriteFileWithParents(
        *repo + "/.agents/skills/shared/SKILL.md",
        "---\nname: shared\ndescription: Shared project skill\n---\nBODY\n");
  }
  ToolPipeline pipe_a{loop, {.workspace_root = cwd_a}};
  ToolPipeline pipe_b{loop, {.workspace_root = cwd_b}};
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("first"), TextTurn("second")}});

  auto run = [&](ToolPipeline& pipe, const std::string& cwd,
                 const char* session_id) {
    auto session =
        OpenInMemorySession(loop, models, pipe, session_id,
                            {.model = "mock-model",
                             .resources = config::ResourceLoaderOptions{
                                 .cwd = cwd,
                                 .config_dir = config_dir,
                                 .project_trust_override = true,
                                 .no_prompt_templates = true,
                                 .no_themes = true}});
    REQUIRE(PromptSync(loop, *session, "hello").has_value());
  };
  run(pipe_a, cwd_a, "cwd-prefix-a");
  run(pipe_b, cwd_b, "cwd-prefix-b");

  const auto requests = models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 2);
  auto static_prefix_bytes = [](const InferenceRequest& request) {
    std::string bytes = request.system;
    for (const auto& tool : request.tools) {
      bytes.push_back('\0');
      bytes += tool.name;
      bytes.push_back('\0');
      bytes += tool.description;
      bytes.push_back('\0');
      bytes += tool.parameters_json;
    }
    return bytes;
  };
  CHECK(static_prefix_bytes(requests[0]) == static_prefix_bytes(requests[1]));
  for (std::string_view name : {"grep", "find"}) {
    CAPTURE(name);
    const auto tool =
        std::ranges::find(requests[0].tools, name, &ToolSchema::name);
    REQUIRE(tool != requests[0].tools.end());
    CheckContainsNone(tool->parameters_json, {repo_a, repo_b, cwd_a, cwd_b});
  }
  CHECK_FALSE(requests[0].cache.routing_key.empty());
  CHECK(requests[0].cache.routing_key == requests[1].cache.routing_key);
  CheckContainsAll(requests[0].system,
                   {"SHARED_PROJECT_RULES", "Shared project skill"});
  CheckContainsNone(requests[0].system,
                    {repo_a, repo_b, cwd_a, cwd_b, "<cwd>", "git_repo:"});
  CheckContainsNone(requests[1].system,
                    {repo_a, repo_b, cwd_a, cwd_b, "<cwd>", "git_repo:"});
  CheckContainsAll(requests[0].system_suffix, {cwd_a, "git_repo: true"});
  CheckContainsAll(requests[1].system_suffix, {cwd_b, "git_repo: true"});
  REQUIRE(requests[0].messages.size() == 1);
  REQUIRE(requests[1].messages.size() == 1);
  CHECK(requests[0].messages[0].content == "hello");
  CHECK(requests[1].messages[0].content == "hello");

  // Non-git workspace reports git_repo: false and top-level entries, frozen
  // across turns within the same session even if new top-level files appear.
  TempDir nongit;
  WriteFileWithParents(nongit.Path() + "/seed.txt", "seed");
  ToolPipeline pipe_ng{loop, {.workspace_root = nongit.Path()}};
  auto ng_models =
      ModelRuntime::CreateMock({.turns = {TextTurn("t1"), TextTurn("t2")}});
  auto ng_session = OpenInMemorySession(
      loop, ng_models, pipe_ng, "cwd-suffix-freeze",
      {.model = "mock-model",
       .resources = config::ResourceLoaderOptions{.cwd = nongit.Path(),
                                                  .config_dir = config_dir,
                                                  .no_prompt_templates = true,
                                                  .no_themes = true}});
  REQUIRE(PromptSync(loop, *ng_session, "turn 1").has_value());
  WriteFileWithParents(nongit.Path() + "/added_mid_session.txt", "late");
  REQUIRE(PromptSync(loop, *ng_session, "turn 2").has_value());
  const auto ng_reqs = ng_models.Inference().RecordedRequests();
  REQUIRE(ng_reqs.size() == 2);
  CheckContainsAll(ng_reqs[0].system_suffix,
                   {nongit.Path(), "git_repo: false", "entries: seed.txt"});
  CHECK(ng_reqs[0].system_suffix == ng_reqs[1].system_suffix);
  CHECK(ng_reqs[1].system_suffix.find("added_mid_session.txt") ==
        std::string::npos);
}

TEST_CASE(
    "SessionCoordinator: three-layer host context and cache routing key") {
  EventLoop loop;
  TempDir root;
  const std::string config_dir = root.Path() + "/cfg";
  const std::string cwd_a = root.Path() + "/ws-a";
  const std::string cwd_b = root.Path() + "/ws-b";
  CreateDirectories(config_dir);
  CreateDirectories(cwd_a);
  CreateDirectories(cwd_b);

  auto seed_skill = [&](const std::string& base, const std::string& name,
                        const std::string& desc) {
    WriteFileWithParents(base + "/skills/" + name + "/SKILL.md",
                         "---\nname: " + name + "\ndescription: " + desc +
                             "\n---\nUse " + name + ".\n");
  };
  seed_skill(config_dir, "kept-skill", "Kept shared skill");
  seed_skill(config_dir, "muted-skill", "Filtered host skill");

  FakeMcpHttpServer mcp_srv{loop};
  REQUIRE(mcp_srv.ok());
  mcp_srv.RequireBearer("ephemeral-secret-token");
  auto mk_mcp_def = [&] {
    auto def = MakeHttpMcpServer("t3-code", mcp_srv.McpUrl());
    def.http.headers.emplace_back("Authorization",
                                  "Bearer ephemeral-secret-token");
    def.exposure = ToolExposure::kDeferred;
    return def;
  };

  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("a-t1"), TextTurn("a-t2"), TextTurn("b-t1")}});

  auto run_session = [&](const std::string& cwd, const std::string& sid,
                         const std::string& host_suffix, bool do_reload) {
    ToolPipeline pipe{loop, {.workspace_root = cwd}};
    SessionMcpAttachment mcp{
        loop, {.mode = SessionMcpMode::kExplicitOnly}, {mk_mcp_def()}};
    auto session = OpenInMemorySession(
        loop, models, pipe, sid,
        {.host_instructions = "STATIC_HOST_POLICY_V1",
         .host_system_suffix = host_suffix,
         .model = "mock-model",
         .resources =
             config::ResourceLoaderOptions{.cwd = cwd,
                                           .config_dir = config_dir,
                                           .project_trust_override = true,
                                           .disabled_skills = {"muted-skill"},
                                           .no_prompt_templates = true,
                                           .no_themes = true},
         .mcp_runtime = &mcp.Port()});
    mcp.BindSession(*session, pipe, cwd);
    REQUIRE(mcp.Start(true, true).has_value());
    REQUIRE(WaitForMcpStartup(loop, mcp).has_value());
    CHECK_FALSE(session->Snapshot().has_committed_genesis);
    REQUIRE(PromptSync(loop, *session, "turn 1").has_value());
    CHECK(session->Snapshot().has_committed_genesis);
    // Filtered skill is absent from both ReadModel resources and genesis.
    CHECK(std::ranges::any_of(
        session->Snapshot().resources.skills,
        [](const auto& s) { return s.name == "kept-skill"; }));
    CHECK_FALSE(std::ranges::any_of(
        session->Snapshot().resources.skills,
        [](const auto& s) { return s.name == "muted-skill"; }));
    if (do_reload) {
      WriteFileWithParents(cwd + "/AGENTS.md", "RELOADED_PROJECT_RULE\n");
      REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(loop, *session,
                                                    ReloadResources{})
                  .has_value());
      REQUIRE(PromptSync(loop, *session, "turn 2").has_value());
    }
    session.reset();
  };

  run_session(cwd_a, "host-ctx-a",
              "<runtime_info>os=linux</runtime_info>\n"
              "<workspace_folders>/ws-a</workspace_folders>",
              /*do_reload=*/true);
  run_session(cwd_b, "host-ctx-b",
              "<runtime_info>os=linux</runtime_info>\n"
              "<workspace_folders>/ws-b</workspace_folders>",
              /*do_reload=*/false);

  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 3U);

  // Layer 1 (Frozen Session Genesis): host_instructions, filtered skills,
  // secret-free MCP summaries, and frozen tool_search+tool_call are identical
  // across turns and across equivalent sessions with different cwd/suffixes.
  CheckContainsAll(
      reqs[0].system,
      {"<host_instructions>", "STATIC_HOST_POLICY_V1", "</host_instructions>",
       "kept-skill", "<mcp_servers>", "mcp__t3-code"});
  CheckContainsNone(reqs[0].system, {"muted-skill", "ephemeral-secret-token",
                                     mcp_srv.McpUrl(), "http://", "<cwd>",
                                     "<runtime_info>", "<workspace_folders>"});
  CHECK(reqs[0].system == reqs[1].system);
  CHECK(reqs[0].system == reqs[2].system);
  CHECK(reqs[0].tools == reqs[1].tools);
  CHECK(reqs[0].tools == reqs[2].tools);

  // Layer 2 (Session-static uncached system_suffix): carries <cwd> +
  // host_system_suffix, never mutates mid-session, and is excluded from the
  // Cache Routing Key so cross-session cold-start prefix caching matches.
  CheckContainsAll(reqs[0].system_suffix,
                   {"<cwd>", cwd_a, "<runtime_info>os=linux</runtime_info>",
                    "<workspace_folders>/ws-a</workspace_folders>"});
  CHECK(reqs[0].system_suffix == reqs[1].system_suffix);
  CheckContainsAll(
      reqs[2].system_suffix,
      {"<cwd>", cwd_b, "<workspace_folders>/ws-b</workspace_folders>"});
  CHECK(reqs[0].system_suffix != reqs[2].system_suffix);
  CHECK_FALSE(reqs[0].cache.routing_key.empty());
  CHECK(reqs[0].cache.routing_key == reqs[1].cache.routing_key);
  CHECK(reqs[0].cache.routing_key == reqs[2].cache.routing_key);

  // Layer 3 (Append-only tail RuntimeContextDelta): reload emits
  // <system_reminder> at message tail without mutating Layer 1 or Layer 2.
  REQUIRE(reqs[1].messages.size() >= 4U);
  CHECK(reqs[1].messages[0] == reqs[0].messages[0]);
  CheckContainsAll(reqs[1].messages[2].content,
                   {"<system_reminder>", "RELOADED_PROJECT_RULE"});
}

TEST_CASE("SessionCoordinator: Open modes, lifecycle, cwd re-rooting") {
  SUBCASE("in-memory, exact session ID, continue, and fork modes") {
    TempSessionDir sdir;
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    auto mk = [] {
      return ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
    };
    {
      auto a = mk();
      auto m = SessionCoordinator::Open(loop, a, pipe, {.model = "mock-model"},
                                        SessionOpenSpec::InMemory("mem-1"));
      REQUIRE(m.has_value());
      CHECK_FALSE((*m)->Snapshot().persisted);
      REQUIRE(PromptSync(loop, **m, "ephem").has_value());
      CHECK(ListPersistedSessions(sdir.path())->empty());
    }
    {
      auto a = mk();
      auto s = OpenDurableSession(
          loop, a, pipe,
          SessionOpenSpec::WithSessionId("prefixXabc", sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *s, "first").has_value());
    }
    {
      auto a = mk();
      CHECK(OpenDurableSession(
                loop, a, pipe,
                SessionOpenSpec::WithSessionId("prefix_ab", sdir.path()),
                {.model = "mock-model"})
                ->Snapshot()
                .records.empty());
    }
    {
      auto a = mk();
      auto cont = OpenDurableSession(loop, a, pipe,
                                     SessionOpenSpec::Continue(sdir.path()),
                                     {.model = "mock-model"});
      CHECK(cont->Snapshot().session_id == "prefixXabc");
      auto fk = OpenDurableSession(
          loop, a, pipe, SessionOpenSpec::Fork("prefixXabc", sdir.path()),
          {.model = "mock-model"});
      CHECK(fk->Snapshot().session_id != "prefixXabc");
      CHECK(fk->Snapshot().parent_session.find("prefixXabc") !=
            std::string::npos);
      CheckErr(SessionCoordinator::Open(
                   loop, a, pipe, {.model = "mock-model"},
                   SessionOpenSpec::Open("no-such-session", sdir.path())),
               ErrorCode::kNotFound);
      CheckErr(cont->Submit(SwitchBranch{.record_id = "r-missing"}),
               ErrorCode::kNotFound);
    }
  }

  SUBCASE("session commands preserve a replayable view of history") {
    TempSessionDir sdir;
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    auto rt =
        ModelRuntime::CreateMock({.turns = {TextTurn("r1"), TextTurn("r2")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New("", sdir.path()),
                                {.model = "mock-model"});
    StreamRecorder stream{*c};
    CHECK(ListPersistedSessions(sdir.path())->empty());
    REQUIRE(PromptSync(loop, *c, "t1").has_value());
    REQUIRE(PromptSync(loop, *c, "t2").has_value());
    const std::string fid = c->Snapshot().session_id,
                      ffile = c->Snapshot().session_locator;
    REQUIRE_FALSE(ffile.empty());
    SUBCASE("names") {
      REQUIRE(c->Submit(SetSessionName{"Sprint 3"}).has_value());
      CHECK(c->Snapshot().session_name == "Sprint 3");
    }
    SUBCASE("label or fork") {
      const auto* e = FindRecord<UserPromptRecord>(
          c->Snapshot(), [](const auto& p) { return p.text == "t2"; });
      REQUIRE(e != nullptr);
      const auto pid = e->id;
      SUBCASE("label") {
        REQUIRE(c->Submit(SetEntryLabel{pid, "ckpt"}).has_value());
        REQUIRE(c->Snapshot().labels.size() == 1);
        CHECK(c->Snapshot().labels[0].target_id == pid);
        CHECK(c->Snapshot().labels[0].label == "ckpt");
      }
      SUBCASE("fork") {
        REQUIRE(c->Submit(ForkSession{.entry_id = pid, .at_entry = false})
                    .has_value());
        CHECK(c->Snapshot().parent_session == ffile);
        CHECK(c->Snapshot().forked_editor_text == "t2");
      }
    }
    SUBCASE("clone") {
      REQUIRE(c->Submit(CloneSession{}).has_value());
      CHECK(c->Snapshot().session_id != fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    SUBCASE("new and resume") {
      REQUIRE(c->Submit(NewSession{}).has_value());
      CHECK(c->Snapshot().records.empty());
      REQUIRE(c->Submit(ResumeSession{fid}).has_value());
      CHECK(c->Snapshot().session_id == fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    SUBCASE("branch switch") {
      REQUIRE(c->Submit(SwitchBranch{.record_id = "", .summary = "reset"})
                  .has_value());
      CHECK(std::holds_alternative<BranchSummaryRecord>(
          *c->Snapshot().records.back().record));
    }
    SUBCASE("export and import") {
      const std::string exp = ws.Path() + "/export.jsonl";
      REQUIRE(c->Submit(ExportSession{exp}).has_value());
      CHECK(ReadFile(exp).find("\"version\":4") != std::string::npos);
      REQUIRE(c->Submit(ImportSession{exp}).has_value());
      CHECK(c->Snapshot().session_id != fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    VerifyPatchesMatchSnapshot(stream, c->Snapshot());
  }

  SUBCASE("cwd re-rooting, fail-closed empty cwd, and bad resume rollback") {
    TempSessionDir sdir, ea, eb;
    EventLoop loop;
    TempDir wa, wb;
    auto seed = [&](const std::string& d, const std::string& cwd,
                    const std::string& sid, const std::string& nm,
                    const std::string& pr) {
      auto a = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
      ToolPipeline p{loop, {.workspace_root = cwd}};
      auto c =
          OpenDurableSession(loop, a, p, SessionOpenSpec::WithSessionId(sid, d),
                             {.model = "mock-model"});
      REQUIRE(c->Submit(SetSessionName{nm}).has_value());
      REQUIRE(PromptSync(loop, *c, pr).has_value());
      return c->Snapshot().session_locator;
    };
    (void)seed(sdir.path(), wa.Path(), "cwd-a", "A", "a");
    (void)seed(sdir.path(), wb.Path(), "cwd-b", "B", "b");

    auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("alive")}});
    ToolPipeline pipe{loop, {.workspace_root = wb.Path()}};
    auto spec = SessionOpenSpec::WithSessionId("cwd-b", sdir.path());
    spec.cwd = wb.Path();
    auto c = OpenDurableSession(
        loop, rt, pipe, std::move(spec),
        {.model = "mock-model", .user_bash_working_directory = wb.Path()});
    REQUIRE(c->Submit(ResumeSession{"cwd-a"}).has_value());
    CHECK(pipe.WorkspaceRoot() == wa.Path());
    REQUIRE(SubmitUserBashAndWait(loop, *c, RunUserBash{.command = "pwd"})
                .has_value());
    const auto* ub =
        std::get_if<UserBashRecord>(c->Snapshot().records.back().record.get());
    REQUIRE(ub != nullptr);
    CHECK(ub->output.find(wa.Path()) != std::string::npos);

    const std::string ext =
        seed(ea.path(), wa.Path(), "ext-good", "Good", "hi");
    CreateDirectories(eb.path());
    const std::string bad = eb.path() + "/corrupt.jsonl";
    WriteFile(bad, "{not-valid-json\n");
    REQUIRE(c->Submit(ResumeSession{ext}).has_value());
    CHECK_FALSE(c->Submit(ResumeSession{bad}).has_value());
    CHECK(c->Snapshot().session_id == "ext-good");
    CHECK(PromptSync(loop, *c, "still ok").has_value());

    const std::string ecwd = eb.path() + "/empty-cwd.jsonl";
    WriteFile(ecwd, EncodeSessionHeaderJson("no-cwd",
                                            "2026-01-01T00:00:00.000Z", "") +
                        "\n");
    REQUIRE(c->Submit(ResumeSession{ecwd}).has_value());
    CHECK(pipe.WorkspaceRoot().empty());
    const auto out = ExecuteBatchSync(
        loop, pipe,
        std::vector<ToolCallRequest>{
            {.id = "w",
             .name = "write",
             .arguments = R"({"path":"x.txt","content":"x"})"}});
    REQUIRE(out.size() == 1);
    CHECK_FALSE(out[0].success);
  }
}

TEST_CASE("SessionCoordinator: settings and async resource interrupts") {
  SUBCASE("MCP updates and interrupt/destroy reaping during init") {
    auto run = [&](std::string_view label, std::optional<SessionCommand> cmd,
                   bool destroy) {
      CAPTURE(label);
      TempDir ws, cd;
      EventLoop loop;
      ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
      ManualStreamRuntime manual{42, "aborted"};
      const std::string gate = ws.Path() + "/initialize.gate",
                        rdy = ws.Path() + "/initialize.pid";
      WriteFile(gate, "open");
      SessionMcpAttachment mcp{
          loop,
          {.mode = SessionMcpMode::kExplicitOnly},
          {MakeFakeStdioMcpServer("demo", "gate-init", ToolExposure::kDirect,
                                  {gate, rdy})}};
      auto owned = OpenInMemorySession(
          loop, manual.Runtime(), pipe, "mcp-lifecycle",
          {.model = "mock-model",
           .resources = config::ResourceLoaderOptions{.cwd = ws.Path(),
                                                      .config_dir = cd.Path()},
           .mcp_runtime = &mcp.Port()});
      auto& c = *owned;
      StreamRecorder stream{c};
      mcp.BindSession(c, pipe, ws.Path());
      REQUIRE(mcp.Start(false, true).has_value());
      auto conn = [&] {
        const auto& s = c.Snapshot().mcp_servers;
        return s.size() == 1 && s[0].name == "demo" &&
               s[0].state == McpServerState::kConnected && s[0].tool_count == 2;
      };
      REQUIRE(PumpUntil(loop, conn));
      const auto servers = c.Snapshot().mcp_servers;
      REQUIRE(::unlink(gate.c_str()) == 0);
      if (!cmd) {
        const auto prev =
            CountPatches<McpStateUpdated>(stream.Captured().patches);
        const std::string opid = ReadFile(rdy);
        REQUIRE_FALSE(opid.empty());
        REQUIRE(c.Submit(SubmitPrompt{"streaming"}).has_value());
        REQUIRE(c.Snapshot().status == SessionStatus::kRunning);
        config::UserSettingsPatch pt;
        pt.hide_thinking_block = true;
        pt.steering_mode = config::QueueDeliveryMode::kAll;
        REQUIRE(c.Submit(UpdateUserSettings{.patch = pt}).has_value());
        CHECK(c.Snapshot().resources.settings.tui.hide_thinking_block);
        CHECK(c.Snapshot().status == SessionStatus::kRunning);
        CHECK(c.Snapshot().mcp_servers == servers);
        CHECK(CountPatches<McpStateUpdated>(stream.Captured().patches) == prev);
        CHECK_FALSE(c.Submit(SwitchBranch{}).has_value());
        REQUIRE(c.Submit(InterruptRun{}).has_value());
        REQUIRE(c.Submit(ManageMcp{.action = McpAction::kStatus}).has_value());
        CHECK(c.Snapshot().mcp_servers == servers);
        CHECK(ReadFile(rdy) == opid);
        return;
      }
      REQUIRE(::unlink(rdy.c_str()) == 0);
      const auto before = c.Snapshot();
      const auto pbefore = stream.Captured().patches.size();
      REQUIRE(c.Submit(*cmd).has_value());
      const pid_t pid = WaitPid(loop, rdy);
      REQUIRE(c.HasActiveWork());
      if (destroy) {
        owned.reset();
      } else {
        REQUIRE(c.Submit(InterruptRun{}).has_value());
        CHECK_FALSE(c.HasActiveWork());
      }
      REQUIRE(WaitForPidDead(loop, pid));
      CHECK(stream.Captured().patches.size() == pbefore);
      if (!destroy) {
        CHECK(c.Snapshot() == before);
        VerifyPatchesMatchSnapshot(stream, c.Snapshot());
        WriteFile(gate, "open");
        REQUIRE(c.Submit(ReloadResources{}).has_value());
        REQUIRE(PumpUntil(loop, [&] { return !c.HasActiveWork(); }));
        CHECK(conn());
        CHECK(CountPatches<ResourcesReloaded>(stream.Captured().patches) > 0);
      }
    };
    const ManageMcp rec{.action = McpAction::kReconnect, .server = "demo"};
    run("settings_during_prompt", std::nullopt, false);
    run("interrupt_reload", ReloadResources{}, false);
    run("interrupt_reconnect", rec, false);
    run("destroy_reload", ReloadResources{}, true);
    run("destroy_reconnect", rec, true);
  }

  SUBCASE("Reloading resources with OffloadPool responds to Interrupt") {
    EventLoop loop;
    auto pool = OffloadPool::Create(loop, 1);
    REQUIRE(pool.has_value());
    TempDir ws, cd;
    WriteFileWithParents(ws.Path() + "/.pike/prompts/fast.md", "body");
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock({});
    auto c = OpenInMemorySession(
        loop, rt, pipe, "s-offload",
        {.model = "mock-model",
         .resources =
             config::ResourceLoaderOptions{.cwd = ws.Path(),
                                           .config_dir = cd.Path(),
                                           .project_trust_override = false},
         .offload_pool = pool->get()});
    REQUIRE(
        SubmitAndWaitPatch<ResourcesReloaded>(
            loop, *c,
            SetProjectTrust{.action = ProjectTrustAction::kTrustSessionOnly},
            5s)
            .has_value());
    CHECK(c->Snapshot().resources.project_trusted);
    CHECK(c->Snapshot().resources.prompt_templates.size() == 1);
    REQUIRE(c->Submit(ReloadResources{}).has_value());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    CHECK_FALSE(c->HasActiveWork());
  }
}

TEST_CASE(
    "SessionCoordinator: InterruptRun settles foreground bash as Aborted") {
  SessionHarness h{
      {.turns = {ToolTurn({MakeToolCall(
           "c_trap_bash", "bash",
           R"({"command":"trap '' TERM; echo partial-before-abort; exec sleep 60"})")})}},
      "s-bash-adr0003",
      {.model = "mock-model"},
      {.bash = {.termination_grace = 500ms, .interrupt_settle_wait = 150ms}}};
  std::string obs;
  bool interrupted = false;
  std::optional<EventLoop::Deadline> at;
  auto sub = OnPatch<ToolOutputDelta>(h.coordinator, [&](const auto& d) {
    if (d.tool_call_id != "c_trap_bash") return;
    obs += d.text;
    if (!interrupted && obs.contains("partial-before-abort\n")) {
      at = EventLoop::Now();
      interrupted = h.Submit(InterruptRun{}).has_value();
    }
  });
  const auto res = h.Prompt("go");
  REQUIRE(interrupted);
  REQUIRE(at.has_value());
  CHECK(EventLoop::Now() - *at < 450ms);
  CheckErr(res, ErrorCode::kCancelled);
  CHECK(h.Snapshot().last_outcome == RunOutcome::kAborted);
  const auto* t = h.FindTool("c_trap_bash");
  REQUIRE(t != nullptr);
  CHECK_FALSE(t->success);
  CHECK(t->error_code == "Cancelled");
  CHECK(t->content.find("Error[") == std::string::npos);
  CHECK(t->content.find("partial-before-abort\n") != std::string::npos);
  CHECK(t->content.ends_with("Command aborted"));
  CHECK(t->details_json.find(R"("execution_stop":"aborted")") !=
        std::string::npos);
  REQUIRE(PumpLoopFor(h.loop, 650ms).has_value());
}

TEST_CASE("SessionCoordinator: stop_reason matrix and interrupt precedence") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("12-cell outcome x finish_reason matrix") {
    using F = FinishReason;
    using O = RunOutcome;
    const auto ce = MakeError(ErrorCode::kCancelled, "cancelled");
    const auto be = MakeError(ErrorCode::kUpstreamBadRequest, "bad req");
    struct Row {
      F fin;
      O out;
      std::optional<Error> err;
      std::string_view stop, label;
    };
    const Row kRows[] = {
        {F::kStop, O::kCompleted, {}, "stop", "ok/stop"},
        {F::kLength, O::kCompleted, {}, "length", "ok/len"},
        {F::kToolCalls, O::kCompleted, {}, "tool_calls", "ok/tc"},
        {F::kContentFilter, O::kCompleted, {}, "error", "ok/cf"},
        {F::kStop, O::kAborted, ce, "aborted", "ab/stop"},
        {F::kLength, O::kAborted, ce, "aborted", "ab/len"},
        {F::kToolCalls, O::kAborted, ce, "aborted", "ab/tc"},
        {F::kContentFilter, O::kAborted, ce, "aborted", "ab/cf"},
        {F::kStop, O::kError, be, "error", "er/stop"},
        {F::kLength, O::kError, be, "error", "er/len"},
        {F::kToolCalls, O::kError, be, "error", "er/tc"},
        {F::kContentFilter, O::kError, be, "error", "er/cf"},
    };
    for (const auto& r : kRows) {
      CAPTURE(r.label);
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {{.events = {TextDelta{"partial"}, StreamFinished{r.fin}},
                      .terminal_error = r.err}}},
          "s-stop-matrix",
          {.model = "mock-model"}};
      Status res;
      const auto rf = RunCapture(loop, run.coordinator, "probe", &res);
      REQUIRE(rf.has_value());
      CHECK(rf->outcome == r.out);
      CHECK(run.coordinator.Snapshot().last_outcome == r.out);
      if (r.out == O::kCompleted) {
        CHECK(res.has_value());
        CHECK(rf->finish_reason == r.fin);
      } else {
        CHECK_FALSE(res.has_value());
      }
      const auto* turn = FindRecord<AssistantTurnRecord>(
          run.coordinator.Snapshot(), [](const auto&) { return true; });
      REQUIRE(turn != nullptr);
      CHECK(std::get<AssistantTurnRecord>(*turn->record).stop_reason == r.stop);
    }
  }

  SUBCASE("Interrupt beats concurrent error; provider error vs kCancelled") {
    ManualStreamRuntime manual{1, "upstream 500",
                               ErrorCode::kUpstreamServerError};
    auto c = OpenInMemorySession(loop, manual.Runtime(), pipe,
                                 "s-int-beats-err", {.model = "mock-model"});
    std::optional<RunFinished> rf;
    auto sub = OnPatch<RunFinished>(*c, [&](const auto& f2) { rf = f2; });
    REQUIRE(c->Submit(SubmitPrompt{"go"}).has_value());
    REQUIRE(c->HasActiveWork());
    REQUIRE(manual.Streams().size() == 1);
    manual.EmitEvent(manual.Streams()[0].op, TextDelta{"partial"});
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    sub.Reset();
    REQUIRE(rf.has_value());
    CHECK(rf->outcome == RunOutcome::kAborted);
    CHECK(rf->error_code == "UpstreamServerError");
    CHECK(rf->error_message == "upstream 500");
    const auto& snap = c->Snapshot();
    CHECK(snap.last_outcome == RunOutcome::kAborted);
    CHECK(snap.last_error_code.empty());
    CHECK(snap.last_error_message.empty());
    REQUIRE(c->LastRunError().has_value());
    CHECK(c->LastRunError()->code == ErrorCode::kUpstreamServerError);
    CHECK(c->LastRunError()->message == "upstream 500");
    const auto* turn =
        FindRecord<AssistantTurnRecord>(snap, [](const auto&) { return true; });
    REQUIRE(turn != nullptr);
    CHECK(std::get<AssistantTurnRecord>(*turn->record).stop_reason ==
          "aborted");

    SessionCoordinator::Config nr{.model = "mock-model"};
    nr.recovery.max_retries = 0;
    for (const auto& [code, msg, out, en] : std::initializer_list<
             std::tuple<ErrorCode, const char*, RunOutcome, const char*>>{
             {ErrorCode::kUpstreamServerError, "500", RunOutcome::kError,
              "UpstreamServerError"},
             {ErrorCode::kCancelled, "transfer cancelled", RunOutcome::kAborted,
              ""}}) {
      CAPTURE(msg);
      SessionTestFixture::Run r{
          loop, pipe, {.turns = {ErrorTurn(code, msg)}}, "s-err", nr};
      CheckErr(PromptSync(loop, r.coordinator, "p"), code);
      CHECK(r.coordinator.Snapshot().last_outcome == out);
      CHECK(r.coordinator.Snapshot().last_error_code == en);
    }
  }
}

TEST_CASE("SessionCoordinator: CycleModel/Thinking and live CatalogUpdated") {
  auto has_diag = [](const ReadModelBase& s) {
    return std::ranges::any_of(s.resources.diagnostics, [](const auto& d) {
      return d.scope == "compaction";
    });
  };

  SUBCASE("CycleModel and CycleThinkingLevel follow catalog scopes") {
    SessionTestFixture f;
    auto models = ModelRuntime::CreateMock(
        {.models = {
             {.id = "claude-sonnet-4-5",
              .name = "Sonnet",
              .provider = "anthropic",
              .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kMedium,
                                   ThinkingLevel::kHigh},
              .context_window = 200000},
             {.id = "gpt-4o-mini",
              .name = "4o-mini",
              .provider = "openai",
              .context_window = 128000}}});
    const auto av = models.Catalog().AvailableModels();
    models.Catalog().SetScopedModels(
        {{av[0], ThinkingLevel::kHigh}, {av[1], {}}});
    auto c = OpenInMemorySession(f.loop, models, f.pipeline, "s-cycle",
                                 {.model = "claude-sonnet-4-5",
                                  .provider = "anthropic",
                                  .thinking = ThinkingLevel::kHigh});
    auto t1 = c->CycleThinkingLevel();
    REQUIRE(t1.has_value());
    REQUIRE(t1->has_value());
    CHECK(**t1 == ThinkingLevel::kOff);
    CHECK(c->Snapshot().thinking_level == "off");
    auto t2 = c->CycleThinkingLevel();
    REQUIRE(t2.has_value());
    REQUIRE(t2->has_value());
    CHECK(**t2 == ThinkingLevel::kLow);

    auto m1 = c->CycleModel(false);
    REQUIRE(m1.has_value());
    REQUIRE(m1->has_value());
    CHECK((*m1)->model.id == "gpt-4o-mini");
    CHECK((*m1)->thinking_level == ThinkingLevel::kOff);
    CHECK((*m1)->is_scoped);
    CHECK(c->Snapshot().model == "gpt-4o-mini");
    CHECK(c->Snapshot().provider == "openai");
    CHECK(c->Snapshot().thinking_level == "off");

    auto tn = c->CycleThinkingLevel();
    REQUIRE(tn.has_value());
    CHECK_FALSE(tn->has_value());

    auto m2 = c->CycleModel(true);
    REQUIRE(m2.has_value());
    REQUIRE(m2->has_value());
    CHECK((*m2)->model.id == "claude-sonnet-4-5");
    CHECK((*m2)->thinking_level == ThinkingLevel::kHigh);
    CHECK(c->Snapshot().thinking_level == "high");

    REQUIRE(c->Submit(CloseSession{}).has_value());
    CHECK_FALSE(c->CycleModel().has_value());
    CHECK_FALSE(c->CycleThinkingLevel().has_value());
  }

  SUBCASE("live CatalogUpdated refreshes context window and hot-add/remove") {
    EventLoop loop;
    IsolatedConfigEnv env;
    CreateDirectories(env.ConfigDir());
    CreateDirectories(env.DataDir());
    CreateDirectories(env.StateDir());
    LoopbackHttpServer srv{
        loop, [](std::string_view) {
          return sse::JsonResponse(
              R"({"data":[{"id":"custom-gw-model","context_window":131072}]})");
        }};
    REQUIRE(srv.ok());
    auto http = HttpClient::Create(loop);
    REQUIRE(http.has_value());
    {
      RuntimeConfig rc;
      rc.providers["gw"] = {
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .base_url = srv.BaseUrl() + "/v1"};
      rc.default_provider = "gw";
      rc.default_model = "gw/custom-gw-model";
      auto models = ModelRuntime::FromConfig(*http, std::move(rc));
      ToolPipeline pipe{loop, {.workspace_root = env.Root()}};
      auto c = OpenInMemorySession(
          loop, models, pipe, "s-live-meta",
          {.model = "gw/custom-gw-model", .provider = "gw"});
      REQUIRE(c->CurrentModelInfo().has_value());
      CHECK(c->CurrentModelInfo()->context_window == 0);
      CHECK(has_diag(c->Snapshot()));
      REQUIRE(RunTaskSync(loop, models.Catalog().Refresh({.provider = "gw",
                                                          .force_refresh = true,
                                                          .save_cache = false}))
                  .has_value());
      REQUIRE(c->CurrentModelInfo().has_value());
      CHECK(c->CurrentModelInfo()->context_window == 131072);
      CHECK_FALSE(has_diag(c->Snapshot()));
    }
    {
      auto oo = env.MakeOpenOptions();
      oo.project_trusted = false;
      oo.allow_env_mock = false;
      auto opened = ModelRuntime::Open(*http, oo);
      REQUIRE(opened.has_value());
      ModelRuntime models = std::move(*opened);
      ToolPipeline pipe{loop, {.workspace_root = env.Root()}};
      auto c = OpenInMemorySession(loop, models, pipe, "s-hot-sync");
      CHECK(c->Snapshot().model.empty());
      AddProviderRequest req{
          .name = "gw",
          .base_url = srv.BaseUrl() + "/v1",
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .auth_mode = ProviderAuthMode::kNoAuth,
          .allow_insecure_http = true,
          .default_model = std::string{"gw/custom-gw-model"}};
      REQUIRE(models.Providers().Add(req).has_value());
      CHECK(c->Snapshot().model == "gw/custom-gw-model");
      CHECK(c->Snapshot().provider == "gw");
      REQUIRE(models.Providers().Remove("gw").has_value());
      CHECK(c->Snapshot().model.empty());
      CHECK(c->Snapshot().provider.empty());
      c.reset();
      req.default_model.reset();
      REQUIRE(models.Providers().Add(req).has_value());
    }
  }
}
