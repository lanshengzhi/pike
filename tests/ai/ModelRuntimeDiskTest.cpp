#include "TestDsl.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"

#include <sys/stat.h>

#include <algorithm>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;
namespace sse = pike::test::sse;

using P = ProviderProtocol;
using AM = ProviderAuthMode;
using AS = ProviderAuthSource;
using MP = MetadataProvenance;

ModelRuntime OpenOrFail(HttpClient& http, const OpenOptions& o) {
  auto r = ModelRuntime::Open(http, o);
  REQUIRE(r.has_value());
  return std::move(*r);
}

void WriteCache(const OpenOptions& o, std::string_view prov,
                std::string_view url, std::int64_t ts, std::string_view models,
                std::string_view etag = {}) {
  std::string s = R"({"version":1,"providers":{")" + std::string{prov} +
                  R"(":{"endpoint_url":")" + std::string{url} +
                  R"(/v1/models","fetched_at_unix_sec":)" + std::to_string(ts);
  if (!etag.empty()) s += R"(,"etag":")" + std::string{etag} + "\"";
  s += R"(,"models":)" + std::string{models} + "}}}";
  REQUIRE(
      TryWriteFileWithParents(config::ModelCatalogCachePath(o.state_dir), s));
}

AddProviderRequest Gw(std::string n, std::string u, AM a = AM::kNoAuth,
                      std::string k = {}) {
  return {.name = std::move(n),
          .base_url = std::move(u),
          .protocol = P::kOpenAiChatCompletions,
          .auth_mode = a,
          .api_key = std::move(k)};
}

}  // namespace

TEST_CASE(
    "ModelRuntime::Open: disk config, 0600 credentials, invalid protocol, "
    "overrides, and PIKE_PROVIDER=mock") {
  IsolatedConfigEnv env;
  REQUIRE_FALSE(env.Root().empty());
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE("config.json, 0600 credentials, cache, and invalid protocol") {
    LoopbackHttpServer srv{loop, [](std::string_view r) {
                             return r.find("POST /v1/chat/completions") !=
                                            std::string_view::npos
                                        ? sse::OpenAiChatReply("ok from valid")
                                        : HttpResponseScript{.status = 404};
                           }};
    REQUIRE(srv.ok());
    const OpenOptions opts = env.MakeOpenOptions();
    env.WriteUserConfig(
        R"({"gateway":{"idle_timeout_ms":2500},"providers":{"broken_gw":{"protocol":"not_a_real_protocol","base_url":"http://127.0.0.1:9999/v1"},"valid_gw":{"protocol":"openai_chat_completions","base_url":")" +
        srv.BaseUrl() +
        R"(/v1","models":[{"id":"coder-1","context_window":131072,"reasoning_levels":[]}]}}})");
    const config::ProviderCredentialStore cred{opts.data_dir};
    REQUIRE(cred.Set("anthropic", "sk-ant-disk").has_value());
    WriteCache(opts, "valid_gw", srv.BaseUrl(), 4102444800,
               R"([{"id":"cached-model","context_window":65536}])");

    ModelRuntime rt = OpenOrFail(http, opts);
    const auto brk = rt.Catalog().FindProvider("broken_gw");
    REQUIRE(brk.has_value());
    CHECK_FALSE(brk->protocol.has_value());
    CHECK(brk->protocol_name == "not_a_real_protocol");
    CHECK_FALSE(brk->ready);
    CheckHas(brk->missing_reason, "not_a_real_protocol");
    CHECK(std::ranges::any_of(rt.Catalog().Diagnostics(), [](const auto& d) {
      return d.find("not_a_real_protocol") != std::string::npos &&
             d.find("broken_gw") != std::string::npos;
    }));
    const auto ant = rt.Catalog().FindProvider("anthropic");
    REQUIRE(ant.has_value());
    CHECK(ant->ready);
    CHECK(ant->auth_source == AS::kStored);
    CHECK(ant->has_stored_key);
    const auto vg = rt.Catalog().FindProvider("valid_gw");
    REQUIRE(vg.has_value());
    CHECK(vg->protocol == P::kOpenAiChatCompletions);
    CHECK(vg->ready);
    for (const auto& [k, p, ctx] :
         std::initializer_list<std::tuple<const char*, MP, std::int64_t>>{
             {"valid_gw/coder-1", MP::kDeclared, 131072},
             {"valid_gw/cached-model", MP::kCached, 65536}}) {
      CAPTURE(k);
      const auto m = rt.Catalog().ResolveModel(k);
      REQUIRE(m.has_value());
      CHECK(m->provenance == p);
      CHECK(m->context_window == ctx);
    }
    StreamEventCollector col;
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(
                                  {.model = "valid_gw/coder-1",
                                   .messages = {{.role = MessageRole::kUser,
                                                 .content = "hi"}}},
                                  col.Callback()))
                .has_value());
    CHECK(col.text == "ok from valid");

    REQUIRE(::chmod(cred.path().c_str(), 0644) == 0);
    const auto bad = ModelRuntime::Open(http, opts);
    CheckErr(bad, ErrorCode::kPermissionDenied);
    CheckHas(bad.error().message, "chmod 600");
    REQUIRE(::chmod(cred.path().c_str(), 0600) == 0);
  }

  SUBCASE("CLI overrides, offline, idle timeout, Project Trust, and mock") {
    LoopbackHttpServer srv{
        loop, [](std::string_view) {
          return sse::StreamBuilder{}.ChatDelta("slow").Response({300});
        }};
    REQUIRE(srv.ok());
    const OpenOptions opts = env.MakeOpenOptions();
    env.WriteUserConfig(
        R"({"gateway":{"idle_timeout_ms":60},"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
        srv.BaseUrl() + R"(/v1","models":[{"id":"alpha"},{"id":"beta"}]}}})");
    env.WriteProjectConfig(
        R"({"providers":{"proj_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4123/v1","prompt_cache_scope":"off"},"sess_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4123/v1","prompt_cache_scope":"session"}}})");
    {
      ScopedEnv off{"PIKE_OFFLINE", "true"};
      OpenOptions c = opts;
      c.provider_override = "gw";
      c.api_key_override = "sk-cli-override";
      c.model_scope_patterns = {"gw/beta"};
      ModelRuntime rt = OpenOrFail(http, c);
      CHECK(rt.Catalog().IsOffline());
      CHECK(rt.Catalog().PromptCacheScopeFor("gw/alpha") ==
            PromptCacheScope::kPrefix);
      CHECK_FALSE(rt.Catalog().FindProvider("proj_gw").has_value());
      const auto gw = rt.Catalog().FindProvider("gw");
      REQUIRE(gw.has_value());
      CHECK(gw->ready);
      CHECK(gw->auth_source == AS::kDirect);
      REQUIRE(rt.Catalog().ScopedModels().size() == 1);
      CHECK(rt.Catalog().ScopedModels().front().model.id == "beta");
      CheckErr(RunTaskSync(loop, rt.Inference().Stream(
                                     {.model = "gw/alpha",
                                      .messages = {{.role = MessageRole::kUser,
                                                    .content = "p"}}},
                                     [](const auto&) {})),
               ErrorCode::kTimeout);
    }
    env.TrustProject();
    {
      ModelRuntime tr = OpenOrFail(http, opts);
      CHECK(tr.Catalog().FindProvider("proj_gw").has_value());
      CHECK(tr.Catalog().PromptCacheScopeFor("proj_gw/m") ==
            PromptCacheScope::kOff);
      CHECK(tr.Catalog().PromptCacheScopeFor("sess_gw/m") ==
            PromptCacheScope::kSession);
    }
    {
      ScopedEnv me{"PIKE_PROVIDER", "mock"};
      for (const bool allow : {true, false}) {
        CAPTURE(allow);
        OpenOptions mo = opts;
        mo.allow_env_mock = allow;
        CHECK(OpenOrFail(http, mo).Inference().IsMock() == allow);
      }
    }
    {
      OpenOptions inf = opts;
      inf.api_key_override = "sk-inferred-oai";
      inf.model_pattern = "openai/gpt-5";
      const auto oai = OpenOrFail(http, inf).Catalog().FindProvider("openai");
      REQUIRE(oai.has_value());
      CHECK(oai->ready);
      CHECK(oai->auth_source == AS::kDirect);
      OpenOptions amb = opts;
      amb.api_key_override = "sk-ambiguous";
      CheckErr(ModelRuntime::Open(http, amb), ErrorCode::kInvalidArgument);
    }
  }
}

TEST_CASE(
    "ModelRuntime::Providers: Add/Login/Logout/Remove/Reload, rollback, "
    "secret scrubbing, and PIKE_PROVIDER precedence") {
  IsolatedConfigEnv env;
  REQUIRE_FALSE(env.Root().empty());
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  const OpenOptions opts = env.MakeOpenOptions();

  SUBCASE("Add, auth transitions, Login/Logout, Remove, and non-disk errors") {
    ModelRuntime rt = OpenOrFail(http, opts);
    int upd = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++upd; });
    for (const auto& bad : std::initializer_list<AddProviderRequest>{
             {.name = "bad_gw",
              .base_url = "http://192.168.1.50:4000/v1",
              .auth_mode = AM::kStoredKey,
              .api_key = "sk-test",
              .allow_insecure_http = false},
             {.name = "remote_noauth",
              .base_url = "https://gw.example.test/v1",
              .auth_mode = AM::kNoAuth}}) {
      CAPTURE(bad.name);
      CheckErr(rt.Providers().Add(bad), ErrorCode::kInvalidArgument);
    }
    CHECK(upd == 0);

    const std::string sec = "sk-super-secret-gw-999";
    const auto add =
        rt.Providers().Add({.name = "my_gw",
                            .base_url = "https://gw.example.test/v1///",
                            .auth_mode = AM::kStoredKey,
                            .api_key = sec,
                            .default_model = "coder-xl"});
    REQUIRE(add.has_value());
    CHECK(add->base_url == "https://gw.example.test/v1");
    CHECK(add->credential_saved);
    CHECK(add->default_model == std::optional<std::string>{"my_gw/coder-xl"});
    CHECK(upd == 1);
    const auto gw = rt.Catalog().FindProvider("my_gw");
    REQUIRE(gw.has_value());
    CHECK(gw->configured);
    CHECK(gw->ready);
    CHECK(gw->auth_source == AS::kStored);
    CHECK(rt.Catalog().DefaultModel() == "my_gw/coder-xl");
    CHECK(ReadFileOrEmpty(opts.config_dir + "/config.json").find(sec) ==
          std::string::npos);
    struct stat st{};
    REQUIRE(::stat(add->credentials_path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    const std::string lu = "http://127.0.0.1:4000/v1";
    REQUIRE(rt.Providers()
                .Add(Gw("local_gw", lu, AM::kStoredKey, "sk-1"))
                .has_value());
    CHECK(rt.Catalog().FindProvider("local_gw")->auth_source == AS::kStored);
    REQUIRE(rt.Providers().Add(Gw("local_gw", lu, AM::kNoAuth)).has_value());
    CHECK(rt.Catalog().FindProvider("local_gw")->auth_source == AS::kLoopback);
    CHECK_FALSE(rt.Providers().Logout("local_gw").value_or(true));

    ScopedEnv ck{"LOCAL_GW_KEY", std::nullopt};
    REQUIRE(rt.Providers()
                .Add(Gw("local_gw", lu, AM::kStoredKey, "sk-2"))
                .has_value());
    REQUIRE(rt.Providers()
                .Add({.name = "local_gw",
                      .base_url = lu,
                      .auth_mode = AM::kEnvVar,
                      .api_key_env = "LOCAL_GW_KEY"})
                .has_value());
    const auto eg = rt.Catalog().FindProvider("local_gw");
    REQUIRE(eg.has_value());
    CHECK_FALSE(eg->ready);
    CHECK(eg->auth_source == AS::kMissing);
    CHECK_FALSE(rt.Providers().Logout("local_gw").value_or(true));

    const int bl = upd;
    const auto li = rt.Providers().Login("openai", "sk-oai-live-key");
    REQUIRE(li.has_value());
    CHECK(li->name == "openai");
    CHECK(li->ready);
    CHECK(upd == bl + 1);
    CHECK(rt.Catalog().FindProvider("openai")->auth_source == AS::kStored);
    const auto lo = rt.Providers().Logout("openai");
    REQUIRE(lo.has_value());
    CHECK(*lo);
    CHECK(upd == bl + 2);
    CHECK_FALSE(rt.Catalog().FindProvider("openai")->ready);
    CHECK_FALSE(rt.Providers().Logout("openai").value_or(true));

    const int br = upd;
    const auto rm = rt.Providers().Remove("my_gw");
    REQUIRE(rm.has_value());
    CHECK(rm->removed_config);
    CHECK(rm->removed_credential);
    CHECK_FALSE(rm->is_preset);
    CHECK(upd == br + 1);
    CHECK_FALSE(rt.Catalog().FindProvider("my_gw").has_value());
    CHECK(rt.Catalog().DefaultModel().empty());

    ModelRuntime fc = ModelRuntime::FromConfig(http, {});
    ModelRuntime mk = ModelRuntime::CreateMock({});
    for (const auto& [lbl, r] :
         std::initializer_list<std::pair<const char*, ModelRuntime*>>{
             {"FromConfig", &fc}, {"CreateMock", &mk}}) {
      CAPTURE(lbl);
      CheckErr(r->Providers().Add(Gw("gw", lu)), ErrorCode::kInvalidArgument);
      CheckErr(r->Providers().Login("openai", "sk"),
               ErrorCode::kInvalidArgument);
      CheckErr(r->Providers().Logout("openai"), ErrorCode::kInvalidArgument);
      CheckErr(r->Providers().Remove("openai"), ErrorCode::kInvalidArgument);
      CheckErr(RunTaskSync(loop, r->Providers().Reload()),
               ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("Reload, credential rollback, auth-header scrubbing, PIKE_PROVIDER") {
    LoopbackHttpServer srv{
        loop, [](std::string_view) {
          return sse::JsonResponse(
              R"({"data":[{"id":"reloaded-model","context_window":131072}]})",
              200, {{"ETag", "\"r1\""}});
        }};
    REQUIRE(srv.ok());
    ModelRuntime rt = OpenOrFail(http, opts);
    CHECK(rt.Catalog().AvailableModels().empty());
    int upd = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++upd; });

    env.WriteUserConfig(
        R"({"providers":{"ext_gw":{"protocol":"openai_chat_completions","base_url":")" +
        srv.BaseUrl() + R"(/v1"}}})");
    const auto rel =
        RunTaskSync(loop, rt.Providers().Reload({.refresh_catalog = true}));
    REQUIRE(rel.has_value());
    CHECK(upd >= 1);
    CHECK(rel->models.size() == 1);
    CHECK(rel->refresh.has_value());
    CHECK(rel->models.front().id == "reloaded-model");
    CHECK(rt.Catalog().ResolveModel("ext_gw/reloaded-model").has_value());

    env.WriteUserConfig(R"({})");
    const auto rel0 =
        RunTaskSync(loop, rt.Providers().Reload({.refresh_catalog = false}));
    REQUIRE(rel0.has_value());
    CHECK(rel0->models.empty());
    CHECK(rt.Catalog().AvailableModels().empty());

    for (const auto& [h, v] :
         std::initializer_list<std::pair<const char*, const char*>>{
             {"Authorization", "Bearer sk-leak"},
             {"x-api-key", "sk-leak-ant"},
             {"x-goog-api-key", "sk-leak-gem"}}) {
      CAPTURE(h);
      auto req = Gw("secret_gw", "https://gw.example.test/v1");
      req.extra_headers = {{h, v}};
      const auto rej = rt.Providers().Add(req);
      CheckErr(rej, ErrorCode::kInvalidArgument);
      CheckHas(rej.error().message, "config.json");
    }
    env.WriteUserConfig(
        R"({"providers":{"legacy_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:18080/v1","prompt_cache_scope":"session","extra_headers":{"Authorization":"Bearer sk-legacy-secret","X-Custom-Header":"keep-me"}}}})");
    REQUIRE(rt.Providers()
                .Add(Gw("legacy_gw", "http://127.0.0.1:18089/v1"))
                .has_value());
    const std::string saved = ReadFile(opts.config_dir + "/config.json");
    CheckContainsNone(saved, {"sk-legacy-secret", "Authorization"});
    CheckContainsAll(saved,
                     {"X-Custom-Header", "keep-me", "\"prompt_cache_scope\""});
    CHECK(rt.Catalog().PromptCacheScopeFor("legacy_gw/m") ==
          PromptCacheScope::kSession);

    REQUIRE(rt.Providers()
                .Add(Gw("my_gw", "https://gw.example.test/v1", AM::kStoredKey,
                        "sk-orig"))
                .has_value());
    const config::ProviderCredentialStore store{opts.data_dir};
    auto check_key = [&](std::string_view exp) {
      const auto k = store.Get("my_gw");
      REQUIRE(k.has_value());
      REQUIRE(k->has_value());
      CHECK((*k)->api_key == exp);
    };
    {
      struct Restore {
        std::string p;
        ~Restore() { (void)::chmod(p.c_str(), 0700); }
      } g{opts.config_dir};
      REQUIRE(::chmod(opts.config_dir.c_str(), 0500) == 0);
      CheckErr(rt.Providers().Remove("my_gw"), ErrorCode::kIoError);
    }
    check_key("sk-orig");
    CHECK(rt.Catalog().FindProvider("my_gw").has_value());
    env.WriteUserConfig("{not-valid-json");
    CheckErr(rt.Providers().Add(Gw("my_gw", "https://gw2.example.test/v1",
                                   AM::kStoredKey, "sk-over")),
             ErrorCode::kParseError);
    check_key("sk-orig");
    CheckErr(rt.Providers().Remove("my_gw"), ErrorCode::kParseError);
    check_key("sk-orig");

    env.WriteUserConfig(
        R"({"default_model":"first/alpha","enabled_models":["first/alpha","second/beta"],"providers":{"first":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:18081/v1","models":[{"id":"alpha"}]},"second":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:18082/v1","models":[{"id":"beta"}]}}})");
    {
      ScopedEnv pe{"PIKE_PROVIDER", "second"};
      ModelRuntime r2 = OpenOrFail(http, opts);
      CHECK(r2.Catalog().DefaultModel() == "second/beta");
      for (const auto& sc : std::initializer_list<std::vector<std::string>>{
               {"first/alpha", "second/beta"}, {"first/alpha"}}) {
        CAPTURE(sc.size());
        const auto sel = r2.Catalog().ResolveSelection({.scope_patterns = sc});
        REQUIRE(sel.has_value());
        CHECK(sel->provider == "second");
        CHECK(sel->model_key == "second/beta");
      }
    }
    {
      ScopedEnv pe{"PIKE_PROVIDER", "first"};
      CHECK(OpenOrFail(http, opts).Catalog().DefaultModel() == "first/alpha");
    }
  }
}

TEST_CASE("ModelRuntime::Providers::Probe and Catalog::PrepareForExecution") {
  IsolatedConfigEnv env;
  REQUIRE_FALSE(env.Root().empty());
  EventLoop loop;
  const OpenOptions opts = env.MakeOpenOptions();

  SUBCASE("Probe: saved & candidate targets, trace=false, cache sync, 401") {
    const std::string tp = env.Root() + "/probe-trace.sse";
    ScopedEnv te{"PIKE_TRACE", tp};
    auto hr = HttpClient::Create(loop);
    REQUIRE(hr.has_value());
    HttpClient http = std::move(*hr);
    std::string auth;
    bool r401 = false;
    LoopbackHttpServer srv{
        loop, [&](std::string_view r) {
          auth = ParseRecordedRequest(r).Header("authorization");
          if (r401)
            return sse::JsonResponse(R"({"error":{"message":"invalid key"}})",
                                     401, {}, "Unauthorized");
          if (r.find("GET /alpha/v1/models") != std::string_view::npos)
            return sse::JsonResponse(
                R"({"data":[{"id":"alpha-live","context_window":131072}]})",
                200, {{"ETag", "\"a1\""}});
          if (r.find("GET /beta/v1/models") != std::string_view::npos)
            return sse::JsonResponse(
                R"({"data":[{"id":"beta-unsaved","context_window":65536}]})",
                200, {{"ETag", "\"b1\""}});
          if (r.find("GET /cand/v1/models") != std::string_view::npos)
            return sse::JsonResponse(
                R"({"data":[{"id":"cand-model","context_window":200000}]})",
                200, {{"ETag", "\"c1\""}});
          return sse::JsonResponse(
              R"({"data":[{"id":"m1","context_window":131072},{"id":"m2"},{"id":"m3"},{"id":"m4"},{"id":"m5"},{"id":"m6"}]})",
              200, {{"ETag", "\"p1\""}});
        }};
    REQUIRE(srv.ok());
    ModelRuntime rt = OpenOrFail(http, opts);
    auto probe_c = [&](CandidateProviderTarget t, ProbeOptions o = {}) {
      return RunTaskSync(loop, rt.Providers().Probe(std::move(t), o));
    };
    auto probe_s = [&](std::string n) {
      return RunTaskSync(
          loop, rt.Providers().Probe(SavedProviderTarget{std::move(n)}));
    };

    const auto p = probe_c({.name = "local_gw",
                            .protocol = P::kOpenAiChatCompletions,
                            .base_url = srv.BaseUrl() + "/v1",
                            .api_key = "sk-probe-key"},
                           {.save_cache = true});
    REQUIRE(p.has_value());
    CHECK(p->ok);
    CHECK(p->provider == "local_gw");
    CHECK(p->http_status == 200);
    CHECK(p->model_count == 6);
    CHECK(p->sample_model_ids.size() == 5);
    CheckHas(auth, "Bearer sk-probe-key");
    CheckContainsNone(ReadFileOrEmpty(tp), {"/v1/models", "sk-probe-key"});

    REQUIRE(
        rt.Providers().Add(Gw("local_gw", srv.BaseUrl() + "/v1")).has_value());
    OpenOptions off = opts;
    off.offline = true;
    const auto m1 = OpenOrFail(http, off).Catalog().ResolveModel("local_gw/m1");
    REQUIRE(m1.has_value());
    CHECK(m1->context_window == 131072);
    CHECK(m1->provenance == MP::kCached);

    REQUIRE(rt.Providers()
                .Add(Gw("saved_gw", srv.BaseUrl() + "/v1", AM::kStoredKey,
                        "sk-saved-key"))
                .has_value());
    int upd = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++upd; });
    const auto sp = probe_s("saved_gw");
    REQUIRE(sp.has_value());
    CHECK(sp->ok);
    CHECK(sp->http_status == 200);
    CHECK(sp->model_count == 6);
    CHECK(upd == 1);
    CheckHas(auth, "Bearer sk-saved-key");
    CHECK(rt.Catalog().AvailableModels().size() >= 6);
    CHECK(ReadFileOrEmpty(tp).find("sk-saved-key") == std::string::npos);

    r401 = true;
    const auto fp = probe_s("saved_gw");
    REQUIRE(fp.has_value());
    CHECK_FALSE(fp->ok);
    CHECK(fp->http_status == 401);
    r401 = false;

    CheckErr(probe_c({.name = "bad_remote",
                      .base_url = "http://10.20.30.40:4000/v1",
                      .api_key = "sk",
                      .allow_insecure_http = false}),
             ErrorCode::kInvalidArgument);
    CheckErr(probe_s("no_such"), ErrorCode::kNotFound);
    CheckErr(RunTaskSync(loop, ModelRuntime::CreateMock({}).Providers().Probe(
                                   SavedProviderTarget{"openai"})),
             ErrorCode::kInvalidArgument);

    REQUIRE(rt.Providers()
                .Add(Gw("alpha", srv.BaseUrl() + "/alpha/v1"))
                .has_value());
    REQUIRE(
        rt.Providers().Add(Gw("beta", srv.BaseUrl() + "/beta/v1")).has_value());
    REQUIRE(RunTaskSync(loop, rt.Catalog().Refresh(
                                  {.provider = "alpha", .save_cache = true}))
                .has_value());
    REQUIRE(RunTaskSync(loop, rt.Catalog().Refresh(
                                  {.provider = "beta", .save_cache = false}))
                .has_value());
    const auto cand = probe_c({.name = "cand_gw",
                               .protocol = P::kOpenAiChatCompletions,
                               .base_url = srv.BaseUrl() + "/cand/v1"},
                              {.save_cache = true});
    REQUIRE(cand.has_value());
    CHECK(cand->ok);
    CHECK(cand->model_count == 1);
    for (const auto& [k, ctx] :
         std::initializer_list<std::pair<const char*, std::int64_t>>{
             {"alpha/alpha-live", 131072}, {"beta/beta-unsaved", 65536}}) {
      CAPTURE(k);
      const auto m = rt.Catalog().ResolveModel(k);
      REQUIRE(m.has_value());
      CHECK(m->provenance == MP::kDiscovered);
      CHECK(m->context_window == ctx);
    }
    REQUIRE(rt.Providers()
                .Add(Gw("cand_gw", srv.BaseUrl() + "/cand/v1"))
                .has_value());
    ModelRuntime ort = OpenOrFail(http, off);
    CHECK(ort.Catalog().ResolveModel("cand_gw/cand-model").has_value());
    CHECK(ort.Catalog().ResolveModel("alpha/alpha-live").has_value());
  }

  SUBCASE("PrepareForExecution: zero-ready, mock, offline, warm, 304, cancel") {
    HttpClient http = HttpClient::CreateUntraced(loop);
    const Status z = RunTaskSync(
        loop, OpenOrFail(http, opts).Catalog().PrepareForExecution());
    CheckErr(z, ErrorCode::kAuthError);
    CheckHas(z.error().message, "pike provider");
    CHECK(
        RunTaskSync(
            loop, ModelRuntime::CreateMock({}).Catalog().PrepareForExecution())
            .has_value());

    int reqs = 0, delay = 0;
    std::string inm;
    bool r304 = false, slow = false;
    LoopbackHttpServer srv{
        loop, [&](std::string_view r) {
          ++reqs;
          inm = ParseRecordedRequest(r).Header("if-none-match");
          if (slow) {
            auto x = sse::JsonResponse(R"({"data":[{"id":"slow-model"}]})");
            x.chunk_delays_ms = {delay > 0 ? delay : 500};
            return x;
          }
          if (r304)
            return HttpResponseScript{.status = 304,
                                      .status_text = "Not Modified",
                                      .headers = {{"ETag", "\"e1\""}}};
          return sse::JsonResponse(
              R"({"data":[{"id":"live-coder","context_window":131072}]})", 200,
              {{"ETag", "\"e1\""}});
        }};
    REQUIRE(srv.ok());
    env.WriteUserConfig(
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
        srv.BaseUrl() + R"(/v1"}}})");
    OpenOptions timed = opts;
    timed.cache_ttl = std::chrono::seconds{600};
    const auto cp = config::ModelCatalogCachePath(opts.state_dir);
    auto prep = [&](ModelRuntime& r, int ms = 1500, CancelToken t = {}) {
      return RunTaskSync(
          loop, r.Catalog().PrepareForExecution(
                    {.cold_probe_timeout = std::chrono::milliseconds{ms}}, t));
    };

    {
      OpenOptions off = opts;
      off.offline = true;
      ModelRuntime r = OpenOrFail(http, off);
      REQUIRE(prep(r).has_value());
      CHECK(reqs == 0);
    }
    for (const int step : {0, 1}) {
      CAPTURE(step);
      ModelRuntime r = OpenOrFail(http, timed);
      REQUIRE(prep(r).has_value());
      CHECK(reqs == 1);
      CHECK(r.Catalog().DefaultModel() == "gw/live-coder");
      CHECK(r.Catalog().ResolveModel("gw/live-coder").has_value());
    }
    {
      WriteCache(opts, "gw", srv.BaseUrl(), 1000,
                 R"([{"id":"live-coder","context_window":131072}])",
                 "\\\"e1\\\"");
      r304 = true;
      ModelRuntime r = OpenOrFail(http, timed);
      REQUIRE(r.Catalog().HasProviderCache("gw"));
      REQUIRE(r.Catalog().IsProviderCacheStale("gw"));
      int bg = 0;
      auto sub = r.Catalog().SubscribeUpdated([&]() { ++bg; });
      REQUIRE(prep(r).has_value());
      REQUIRE(PumpUntil(
          loop, [&]() { return reqs == 2 && bg >= 1; },
          std::chrono::seconds{2}));
      CheckHas(inm, "\"e1\"");
      CHECK_FALSE(r.Catalog().IsProviderCacheStale("gw"));
    }
    {
      r304 = false;
      slow = true;
      delay = 500;
      std::error_code ec;
      std::filesystem::remove(cp, ec);
      ModelRuntime r = OpenOrFail(http, timed);
      const auto t0 = EventLoop::Now();
      REQUIRE(prep(r, 80).has_value());
      CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
                EventLoop::Now() - t0)
                .count() < 400);
      CHECK(std::ranges::any_of(r.Catalog().Diagnostics(), [](const auto& d) {
        return d.find("Timed out probing /models") != std::string::npos &&
               d.find("gw") != std::string::npos;
      }));
    }
    {
      std::error_code ec;
      std::filesystem::remove(cp, ec);
      ModelRuntime r = OpenOrFail(http, timed);
      CancelSource cs;
      const auto tid = loop.ScheduleTimerAfter(std::chrono::milliseconds{40},
                                               [&cs]() { cs.Cancel(); });
      const Status st = prep(r, 1500, cs.Token());
      (void)loop.CancelTimer(tid);
      CheckErr(st, ErrorCode::kCancelled);
    }
    {
      delay = 300;
      WriteCache(opts, "gw", srv.BaseUrl(), 1000, R"([{"id":"live-coder"}])",
                 "\\\"e1\\\"");
      {
        ModelRuntime doomed = OpenOrFail(http, timed);
        REQUIRE(prep(doomed).has_value());
      }
      (void)PumpUntil(
          loop, []() { return false; }, std::chrono::milliseconds{80});
    }
  }
}
