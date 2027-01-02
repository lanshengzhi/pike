#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/FileLock.hpp"

#include <unistd.h>

namespace {

using namespace pike;
using namespace pike::config;
using namespace pike::test;
using Sev = DiagnosticSeverity;
using DPT = DefaultProjectTrust;

bool HasDiag(const std::vector<ResourceDiagnostic>& ds, Sev sev,
             std::string_view needle, std::string_view scope = {},
             std::string_view path = {}) {
  return std::ranges::any_of(ds, [&](const auto& d) {
    return d.severity == sev && (scope.empty() || d.scope == scope) &&
           (path.empty() || d.path == path) &&
           d.message.find(needle) != std::string::npos;
  });
}

void CheckResDiags(const std::vector<ResourceDiagnostic>& ds,
                   std::string_view type, std::string_view cap,
                   std::string_view lower, std::string_view cname,
                   std::string_view win, std::string_view lose) {
  REQUIRE(ds.size() == 4);
  CHECK(ds[0].severity == Sev::kWarning);
  CHECK(ds[0].message == std::string{cap} + " path does not exist");
  CHECK(ds[1].severity == Sev::kWarning);
  CHECK(ds[1].message == std::string{lower} + " path is not a markdown file");
  CHECK(ds[2].severity == Sev::kError);
  CHECK(ds[2].message == std::string{cap} + " path does not exist");
  CHECK(ds[3].severity == Sev::kCollision);
  CHECK(ds[3].scope == type);
  CHECK(ds[3].message == "name \"" + std::string{cname} + "\" collision");
  REQUIRE(ds[3].collision.has_value());
  CHECK(ds[3].collision->resource_type == type);
  CHECK(ds[3].collision->winner_path == win);
  CHECK(ds[3].collision->loser_path == lose);
}

}  // namespace

TEST_CASE("AgentPaths resolves XDG/PIKE dirs and canonical workspace paths") {
  SUBCASE("XDG, PIKE_AGENT_DIR, PIKE_*_DIR, and explicit override precedence") {
    TempDir tmp;
    ScopedEnv ce{"PIKE_CONFIG_DIR"}, de{"PIKE_DATA_DIR"}, se{"PIKE_STATE_DIR"},
        ae{"PIKE_AGENT_DIR"}, xc{"XDG_CONFIG_HOME"}, xd{"XDG_DATA_HOME"},
        xs{"XDG_STATE_HOME"}, home{"HOME", tmp.Path()};

    CHECK(*DefaultConfigDir() == tmp.Path() + "/.config/pike");
    CHECK(*DefaultDataDir() == tmp.Path() + "/.local/share/pike");
    CHECK(*DefaultStateDir() == tmp.Path() + "/.local/state/pike");
    CHECK(UserConfigPath(*DefaultConfigDir()) ==
          tmp.Path() + "/.config/pike/config.json");
    CHECK(ProviderCredentialsPath(*DefaultDataDir()) ==
          tmp.Path() + "/.local/share/pike/provider-credentials.json");
    CHECK(ModelCatalogCachePath(*DefaultStateDir()) ==
          tmp.Path() + "/.local/state/pike/model-catalog-cache.json");

    xc.Set(tmp.Path() + "/xc");
    xd.Set(tmp.Path() + "/xd");
    xs.Set(tmp.Path() + "/xs");
    CHECK(*DefaultConfigDir() == tmp.Path() + "/xc/pike");
    CHECK(*DefaultDataDir() == tmp.Path() + "/xd/pike");
    CHECK(*DefaultStateDir() == tmp.Path() + "/xs/pike");

    ae.Set(tmp.Path() + "/agent");
    CHECK(*DefaultConfigDir() == tmp.Path() + "/agent");
    CHECK(*DefaultDataDir() == tmp.Path() + "/agent");
    CHECK(*DefaultStateDir() == tmp.Path() + "/agent");

    ce.Set("~/custom-cfg");
    CHECK(*DefaultConfigDir() == tmp.Path() + "/custom-cfg");
    CHECK(*ResolveConfigDir(tmp.Path() + "/explicit") ==
          tmp.Path() + "/explicit");
  }

  SUBCASE("ResolveWorkspaceCandidatePath: @, Unicode spaces, tilde, symlinks") {
    TempDir tmp;
    const std::string home = tmp.Path() + "/home", ws = tmp.Path() + "/ws",
                      out = tmp.Path() + "/out";
    for (const auto& d :
         {home + "/.ssh", ws + "/.git/hooks", ws + "/spaced dir", out})
      CreateDirectories(d);
    ScopedEnv he{"HOME", home};
    const std::string ch = CanonicalPath(home), cw = CanonicalPath(ws),
                      co = CanonicalPath(out);
    REQUIRE(::symlink(out.c_str(), (ws + "/escape").c_str()) == 0);
    REQUIRE(::symlink((home + "/.ssh/authorized_keys").c_str(),
                      (ws + "/dangling").c_str()) == 0);

    struct Case {
      std::string_view label, in;
      std::string resolved;
      bool within;
    };
    for (const auto& tc :
         {Case{"tilde+unicode", "\xC2\xA0@~/.ssh/id_rsa\xE3\x80\x80",
               ch + "/.ssh/id_rsa", false},
          Case{"spaced-unicode",
               "@spaced\xC2\xA0"
               "dir/a\xE2\x80\xAF"
               "b.txt",
               cw + "/spaced dir/a b.txt", true},
          Case{"symlink-escape", "@escape/secret.txt", co + "/secret.txt",
               false},
          Case{"dangling-symlink", "dangling", ch + "/.ssh/authorized_keys",
               false}}) {
      CAPTURE(tc.label);
      CHECK(ResolveWorkspaceCandidatePath(tc.in, ws) == tc.resolved);
      CHECK(IsPathWithinCanonical(ws, tc.in) == tc.within);
    }
    CHECK_FALSE(IsPathWithinCanonical(ws, "@~/.ssh/id_rsa"));
    CHECK(IsPathWithinCanonical(ws, "@.git/hooks/pre-commit"));
    CHECK_FALSE(IsPathWithinCanonical(ws, "escape/secret.txt"));
  }
}

TEST_CASE("Settings loads, merges, validates, and updates configuration") {
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg", pdir = tmp.Path() + "/proj",
                    ucfg = cdir + "/config.json",
                    pcfg = pdir + "/.pike/config.json";
  ScopedEnv home{"HOME", tmp.Path()};
  auto wu = [&](std::string_view s) { WriteFileWithParents(ucfg, s); };
  auto wp = [&](std::string_view s) { WriteFileWithParents(pcfg, s); };
  auto ld = [&](bool trusted) { return LoadSettings(pdir, cdir, trusted); };

  SUBCASE("trusted project merge, global-only keys, and diagnostics") {
    wu(R"({"$schema":"https://example.invalid/s.json","default_model":"anthropic/claude-sonnet-4-5","default_thinking":"medium","default_project_trust":"never","steering_mode":"all","gateway":{"idle_timeout_ms":45000,"request_timeout_ms":600000},"providers":{"anthropic":{"protocol":"anthropic_messages","base_url":"https://api.anthropic.com","api_key_env":"ANTHROPIC_API_KEY"}},"compaction":{"enabled":true,"reserve_tokens":12000,"keep_recent_tokens":15000},"retry":{"max_retries":5,"base_delay_ms":500},"tui":{"theme":"dark","output_pad":2,"quiet_startup":"header","fullscreen_wheel_scroll_lines":250,"terminal":{"hyperlinks":true,"images":false,"true_color":"auto"}},"default_tools":["read","bash","edit","write"]})");
    wp(R"({"default_model":"openai/gpt-5","default_project_trust":"always","providers":{"openai":{"protocol":"openai_responses","base_url":"https://api.openai.com/v1"}},"compaction":{"reserve_tokens":8000},"gateway":{"request_timeout_ms":90000},"tui":{"mode":"regular"},"default_tools":["+grep","-write"]})");

    const auto u = ld(false);
    CHECK(u.diagnostics.empty());
    CHECK_FALSE(u.project_loaded);
    CHECK(u.merged.default_model ==
          std::optional<std::string>{"anthropic/claude-sonnet-4-5"});
    CHECK(u.merged.gateway.idle_timeout_ms ==
          std::optional<std::uint64_t>{45000});
    CHECK(u.merged.gateway.request_timeout_ms ==
          std::optional<std::uint64_t>{600000});
    CHECK(u.merged.tui.fullscreen_wheel_scroll_lines == "100");
    CHECK(u.merged.tui.terminal.hyperlinks ==
          std::optional<std::string>{"true"});

    const auto t = ld(true);
    CHECK(t.project_loaded);
    CHECK(t.merged.default_model == std::optional<std::string>{"openai/gpt-5"});
    CHECK(t.merged.compaction.reserve_tokens == 8000);
    CHECK(t.merged.compaction.keep_recent_tokens == 15000);
    CHECK(t.merged.providers.size() == 2);
    CHECK(t.merged.tui.mode == "regular");
    CHECK(t.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK(t.merged.gateway.idle_timeout_ms ==
          std::optional<std::uint64_t>{45000});
    CHECK(t.merged.gateway.request_timeout_ms ==
          std::optional<std::uint64_t>{90000});
    CHECK(t.merged.default_project_trust == DPT::kNever);
    CHECK(ApplyToolModifiers({"read", "bash", "edit", "write"},
                             {"+grep", "-write"}) ==
          std::vector<std::string>{"read", "bash", "edit", "grep"});

    wu(R"({"default_model":"gpt-5","defaultModle":"typo","compaction":{"reserve_toknes":1},"tui":{"editor_padding_x":"bad"},"providers":{"g":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"m","contextWindow":1,"pricing":{"inputPerMillion":2.0}}]}}})");
    const auto w = ld(false);
    CHECK(w.merged.default_model == std::optional<std::string>{"gpt-5"});
    REQUIRE(w.diagnostics.size() == 5);
    for (const auto& d : w.diagnostics) {
      CAPTURE(d.message);
      CHECK(d.severity == Sev::kWarning);
      CHECK(d.scope == "config");
      CHECK(d.path == ucfg);
    }
    for (std::string_view f :
         {"defaultModle", "compaction.reserve_toknes", "tui.editor_padding_x",
          "providers.g.models[0].contextWindow",
          "providers.g.models[0].pricing.inputPerMillion"}) {
      CAPTURE(f);
      CHECK(HasDiag(w.diagnostics, Sev::kWarning, f));
    }

    for (const auto& [lbl, body, msg] : std::initializer_list<
             std::tuple<std::string_view, std::string_view, std::string_view>>{
             {"malformed", "{ broken", ""},
             {"non-object", "[1, 2, 3]",
              "invalid user config.json: expected a JSON object"}}) {
      CAPTURE(lbl);
      wu(body);
      const auto bad = ld(false);
      REQUIRE(bad.diagnostics.size() == 1);
      CHECK(bad.diagnostics[0].severity == Sev::kError);
      CHECK(bad.diagnostics[0].scope == "config");
      CHECK(bad.diagnostics[0].path == ucfg);
      if (!msg.empty()) CHECK(bad.diagnostics[0].message == msg);
    }

    wu(R"({"$schema":"https://example.invalid/schema.json","unknown_user_key":1,"tui":{"unknown_tui_key":true}})");
    wp(R"({"unknown_proj_key":2})");
    const auto unk = ld(true);
    REQUIRE(unk.diagnostics.size() == 3);
    for (
        const auto& [p, exact] :
        std::initializer_list<std::pair<std::string_view, std::string_view>>{
            {ucfg, "unknown user config.json key 'unknown_user_key' (ignored)"},
            {ucfg,
             "unknown user config.json key 'tui.unknown_tui_key' (ignored)"},
            {pcfg,
             "unknown project config.json key 'unknown_proj_key' (ignored)"}}) {
      CAPTURE(exact);
      CHECK(std::ranges::any_of(unk.diagnostics, [&](const auto& d) {
        return d.severity == Sev::kWarning && d.scope == "config" &&
               d.path == p && d.message == exact;
      }));
    }
  }

  SUBCASE("Context Compaction model_overrides merge and warning diagnostics") {
    wu(R"({"compaction":{"enabled":true,"reserve_tokens":16384,"keep_recent_tokens":20000,"model_overrides":{"openrouter/anthropic/big-1m":{"reserve_tokens":400000,"keep_recent_tokens":40000},"opencode-go/deepseek-v4.1-flash":{"reserve_tokens":300000}}}})");
    wp(R"({"compaction":{"reserve_tokens":12000,"model_overrides":{"openrouter/anthropic/big-1m":{"keep_recent_tokens":50000}}}})");

    const auto m = ld(true);
    CHECK(m.diagnostics.empty());
    CHECK(m.merged.compaction.reserve_tokens == 12000);
    CHECK(m.merged.compaction.keep_recent_tokens == 20000);
    REQUIRE(m.merged.compaction.model_overrides.size() == 2);
    const auto& big =
        m.merged.compaction.model_overrides.at("openrouter/anthropic/big-1m");
    CHECK(big.reserve_tokens == std::optional<std::size_t>{400000});
    CHECK(big.keep_recent_tokens == std::optional<std::size_t>{50000});
    const auto& ds = m.merged.compaction.model_overrides.at(
        "opencode-go/deepseek-v4.1-flash");
    CHECK(ds.reserve_tokens == std::optional<std::size_t>{300000});
    CHECK_FALSE(ds.keep_recent_tokens.has_value());

    wu(R"({"compaction":{"enabled":false,"reserve_tokens":10000,"model_overrides":{"bad/not-object":123,"bad/fields":{"reserve_tokens":-5,"keep_recent_tokens":30000,"extra_typo":1},"good/model":{"reserve_tokens":200000}}}})");
    const auto d = ld(false);
    CHECK_FALSE(d.merged.compaction.enabled);
    CHECK(d.merged.compaction.reserve_tokens == 10000);
    CHECK_FALSE(d.merged.compaction.model_overrides.contains("bad/not-object"));
    REQUIRE(d.merged.compaction.model_overrides.contains("bad/fields"));
    CHECK_FALSE(d.merged.compaction.model_overrides.at("bad/fields")
                    .reserve_tokens.has_value());
    CHECK(d.merged.compaction.model_overrides.at("bad/fields")
              .keep_recent_tokens == std::optional<std::size_t>{30000});
    REQUIRE(d.merged.compaction.model_overrides.contains("good/model"));
    CHECK(d.merged.compaction.model_overrides.at("good/model").reserve_tokens ==
          std::optional<std::size_t>{200000});
    for (std::string_view k :
         {"compaction.model_overrides.bad/not-object",
          "compaction.model_overrides.bad/fields.reserve_tokens",
          "compaction.model_overrides.bad/fields.extra_typo"}) {
      CAPTURE(k);
      CHECK(HasDiag(d.diagnostics, Sev::kWarning, k));
    }
  }

  SUBCASE("codemode settings defaults, merge, zero budget, and validation") {
    const auto def = ld(false);
    CHECK(def.diagnostics.empty());
    CHECK(def.merged.codemode.mode == "on");
    CHECK(def.merged.codemode.inline_budget == 0U);

    wu(R"({"codemode":{"mode":"only","inline_budget":1500}})");
    wp(R"({"codemode":{"inline_budget":0}})");
    const auto untrusted = ld(false);
    CHECK(untrusted.diagnostics.empty());
    CHECK(untrusted.merged.codemode.mode == "only");
    CHECK(untrusted.merged.codemode.inline_budget == 1500U);

    const auto trusted = ld(true);
    CHECK(trusted.diagnostics.empty());
    CHECK(trusted.merged.codemode.mode == "only");
    CHECK(trusted.merged.codemode.inline_budget == 0U);

    wp(R"({"codemode":{"mode":"on"}})");
    const auto mode_override = ld(true);
    CHECK(mode_override.diagnostics.empty());
    CHECK(mode_override.merged.codemode.mode == "on");
    CHECK(mode_override.merged.codemode.inline_budget == 1500U);

    wu(R"({"codemode":{"mode":"bogus","inline_budget":-5,"extra":true}})");
    const auto bad = ld(false);
    CHECK(bad.merged.codemode.mode == "on");
    CHECK(bad.merged.codemode.inline_budget == 0U);
    for (std::string_view k :
         {"codemode.mode", "codemode.inline_budget", "codemode.extra"}) {
      CAPTURE(k);
      CHECK(HasDiag(bad.diagnostics, Sev::kWarning, k));
    }

    wu(R"({"codemode":{"mode":123,"inline_budget":12.5}})");
    const auto bad_types = ld(false);
    CHECK(bad_types.merged.codemode.mode == "on");
    CHECK(bad_types.merged.codemode.inline_budget == 0U);
    CHECK(HasDiag(bad_types.diagnostics, Sev::kWarning, "codemode.mode"));
    CHECK(HasDiag(bad_types.diagnostics, Sev::kWarning,
                  "codemode.inline_budget"));
  }

  SUBCASE("deep-merges providers, headers, thinking levels, tools, TUI") {
    wu(R"({"default_tools":["read","edit","write"],"http_proxy":"","providers":{"gw":{"protocol":"","base_url":"http://127.0.0.1:4000/v1","api_key_env":"GW_KEY","extra_headers":{"X-User":"1","X-Shared":"user"},"prompt_cache_scope":"SESSION","models":[{"id":"m1","context_window":-100,"max_output_tokens":-5,"pricing":{"input_per_million":-2.0,"output_per_million":5.0,"cache_write_1h_per_million":-1.0}}]}},"tui":{"model_thinking_levels":{"a/m1":"high","shared/m":"low"},"quiet_startup":true,"fullscreen_wheel_scroll_lines":"auto","branch_summary":{"reserve_tokens":10000,"skip_prompt":true},"terminal":{"show_images":false,"image_width_cells":80,"images":"kitty"},"images":{"auto_resize":false,"block_images":true},"markdown":{"code_block_indent":"    "}}})");
    wp(R"({"default_tools":["+grep","-write"],"providers":{"gw":{"extra_headers":{"X-Project":"2","X-Shared":"proj"}}},"tui":{"model_thinking_levels":{"b/m2":"medium","shared/m":"xhigh"},"branch_summary":{"reserve_tokens":20000},"terminal":{"image_width_cells":50}}})");

    const auto r = ld(true);
    for (std::string_view key :
         {"providers.gw.models[0].pricing.input_per_million",
          "providers.gw.models[0].pricing.cache_write_1h_per_million"}) {
      CAPTURE(key);
      CHECK(HasDiag(r.diagnostics, Sev::kWarning, key));
    }
    CHECK_FALSE(r.merged.http_proxy.has_value());
    CHECK(r.merged.default_tools ==
          std::optional<std::vector<std::string>>{
              {"read", "edit", "write", "+grep", "-write"}});
    REQUIRE(r.merged.providers.contains("gw"));
    const auto& gw = r.merged.providers.at("gw");
    CHECK(gw.protocol == "anthropic_messages");
    CHECK(gw.base_url == "http://127.0.0.1:4000/v1");
    CHECK(gw.api_key_env == "GW_KEY");
    CHECK(gw.prompt_cache_scope == std::optional<std::string>{"session"});
    CHECK(gw.extra_headers ==
          std::map<std::string, std::string>{
              {"X-Project", "2"}, {"X-Shared", "proj"}, {"X-User", "1"}});
    REQUIRE(gw.models.size() == 1);
    CHECK(gw.models[0].context_window == 0);
    CHECK(gw.models[0].max_output_tokens == 0);
    REQUIRE(gw.models[0].pricing.has_value());
    CHECK(gw.models[0].pricing->input_per_million == 0.0);
    CHECK(gw.models[0].pricing->output_per_million == 5.0);
    CHECK_FALSE(gw.models[0].pricing->cache_write_1h_per_million.has_value());
    CHECK(r.merged.tui.model_thinking_levels ==
          std::map<std::string, std::string>{
              {"a/m1", "high"}, {"b/m2", "medium"}, {"shared/m", "xhigh"}});
    CHECK(r.merged.tui.quiet_startup == "true");
    CHECK(r.merged.tui.fullscreen_wheel_scroll_lines == "auto");
    CHECK(r.merged.tui.branch_summary.reserve_tokens == 20000);
    CHECK(r.merged.tui.branch_summary.skip_prompt);
    CHECK_FALSE(r.merged.tui.terminal.show_images);
    CHECK(r.merged.tui.terminal.image_width_cells == 50);
    CHECK(r.merged.tui.terminal.images == std::optional<std::string>{"kitty"});
    CHECK_FALSE(r.merged.tui.images.auto_resize);
    CHECK(r.merged.tui.images.block_images);
    CHECK(r.merged.tui.markdown.code_block_indent == "    ");

    wp(R"({"default_tools":["read","bash"]})");
    CHECK(ld(true).merged.default_tools ==
          std::optional<std::vector<std::string>>{{"read", "bash"}});
  }

  SUBCASE("UpdateUserSettings preserves unknown keys, encodes values, errors") {
    CheckErr(UpdateUserSettings("", {}), ErrorCode::kInvalidArgument);
    wu(R"({"default_model":"keep/m0","custom_note":"keep","providers":{"keep":{"protocol":"anthropic_messages","base_url":"http://127.0.0.1:8080"}}})");

    ProviderEndpointConfig gw{
        .protocol = "openai_chat_completions",
        .base_url = "http://127.0.0.1:4000/v1",
        .api_key_env = "GW_TOK",
        .prompt_cache_scope = "session",
        .models = {
            {.id = "gw-pro",
             .context_window = 200000,
             .reasoning_levels = std::vector<std::string>{"low", "xhigh"},
             .pricing =
                 DeclaredModelPricingConfig{.input_per_million = 3.0,
                                            .output_per_million = 15.0,
                                            .cache_write_1h_per_million = 6.0}},
            {.id = "gw-bare", .context_window = 64000},
            {.id = "gw-no-reason",
             .context_window = 64000,
             .reasoning_levels = std::vector<std::string>{}}}};
    UserSettingsPatch patch;
    patch.theme = "dark";
    patch.default_thinking = "high";
    patch.auto_compaction_enabled = false;
    patch.enabled_models = std::vector<std::string>{"anthropic/*"};
    patch.providers["local_gw"] = gw;
    REQUIRE(UpdateUserSettings(cdir, patch).has_value());

    const auto loaded = ld(false);
    CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK_FALSE(loaded.merged.compaction.enabled);
    CHECK(loaded.merged.providers.at("local_gw") == gw);
    CHECK_FALSE(loaded.merged.providers.at("local_gw")
                    .models[1]
                    .reasoning_levels.has_value());
    CHECK(loaded.merged.providers.at("local_gw")
              .models[2]
              .reasoning_levels->empty());
    const auto doc = ParseJson(ReadFile(ucfg));
    CHECK(doc.GetString("custom_note") == "keep");
    const auto& ps = RequireField(doc, "providers");
    CHECK(ps.Contains("keep"));
    const auto& lgw = RequireField(ps, "local_gw");
    CHECK_FALSE(lgw.Contains("api_key"));
    CHECK(lgw.GetString("prompt_cache_scope") == "session");

    wu(R"({"providers":{"bad_scope":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","prompt_cache_scope":"bogus"}}})");
    const auto bad = ld(false);
    REQUIRE(bad.merged.providers.contains("bad_scope"));
    CHECK_FALSE(
        bad.merged.providers.at("bad_scope").prompt_cache_scope.has_value());
    CHECK(HasDiag(bad.diagnostics, Sev::kWarning, "prompt_cache_scope"));

    // Top-level cache_retention & prompt_cache_scope parsing, merging, and
    // validation.
    wu(R"({"cache_retention":"LONG","prompt_cache_scope":"SESSION"})");
    wp(R"({"cache_retention":"none","prompt_cache_scope":"off"})");
    const auto cache_user = ld(false);
    CHECK(cache_user.merged.cache_retention ==
          std::optional<std::string>{"long"});
    CHECK(cache_user.merged.prompt_cache_scope ==
          std::optional<std::string>{"session"});
    const auto cache_proj = ld(true);
    CHECK(cache_proj.merged.cache_retention ==
          std::optional<std::string>{"none"});
    CHECK(cache_proj.merged.prompt_cache_scope ==
          std::optional<std::string>{"off"});

    wu(R"({"cache_retention":"forever","prompt_cache_scope":"global"})");
    const auto bad_cache = ld(false);
    CHECK_FALSE(bad_cache.merged.cache_retention.has_value());
    CHECK_FALSE(bad_cache.merged.prompt_cache_scope.has_value());
    CHECK(HasDiag(bad_cache.diagnostics, Sev::kWarning, "cache_retention"));
    CHECK(HasDiag(bad_cache.diagnostics, Sev::kWarning, "prompt_cache_scope"));
    std::error_code rm_ec;
    (void)std::filesystem::remove(pcfg, rm_ec);

    REQUIRE(UpdateUserSettings(cdir, patch).has_value());
    UserSettingsPatch rm;
    rm.providers["local_gw"] = std::nullopt;
    rm.providers["bad_scope"] = std::nullopt;
    rm.clear_default_model = true;
    REQUIRE(UpdateUserSettings(cdir, rm).has_value());
    const auto after = ld(false);
    CHECK(after.merged.providers.empty());
    CHECK_FALSE(after.merged.default_model.has_value());

    wu(R"({"top_extra":42,"tui":{"nested_extra":"keep-me","model_thinking_levels":{"a/1":"low"}}})");
    UserSettingsPatch p1;
    p1.quiet_startup = "true";
    p1.fullscreen_wheel_scroll_lines = "auto";
    p1.model_thinking_levels["b/2"] = "high";
    p1.model_thinking_levels["a/1"] = std::nullopt;
    p1.enabled_models = std::vector<std::string>{"openai/*"};
    REQUIRE(UpdateUserSettings(cdir, p1).has_value());
    auto d1 = ParseJson(ReadFile(ucfg));
    CHECK(d1.GetInt64("top_extra") == 42);
    CHECK_FALSE(d1.Contains("http_idle_timeout_ms"));
    const auto& t1 = RequireField(d1, "tui");
    CheckStrFields(t1, {{"nested_extra", "keep-me"},
                        {"fullscreen_wheel_scroll_lines", "auto"}});
    CHECK(t1.GetBool("quiet_startup") == true);
    const auto& mtl = RequireField(t1, "model_thinking_levels");
    CHECK_FALSE(mtl.Contains("a/1"));
    CHECK(mtl.GetString("b/2") == "high");

    UserSettingsPatch p2;
    p2.model_thinking_levels["b/2"] = std::nullopt;
    p2.clear_enabled_models = true;
    p2.quiet_startup = "false";
    REQUIRE(UpdateUserSettings(cdir, p2).has_value());
    auto d2 = ParseJson(ReadFile(ucfg));
    CHECK_FALSE(d2.Contains("enabled_models"));
    const auto& t2 = RequireField(d2, "tui");
    CHECK_FALSE(t2.Contains("model_thinking_levels"));
    CHECK(t2.GetBool("quiet_startup") == false);

    wu("{ broken");
    CheckErr(UpdateUserSettings(cdir, p2), ErrorCode::kParseError);

    wu(R"({"default_model":"custom/model-\u001b[31mred\u0007","tui":{"theme":"dark\u001b[0m","editor_padding_x":"bad"}})");
    const auto esc = ld(false);
    CHECK(esc.merged.default_model ==
          std::optional<std::string>{"custom/model-\x1b[31mred\x07"});
    CHECK(esc.merged.tui.theme == std::optional<std::string>{"dark\x1b[0m"});
    REQUIRE(esc.diagnostics.size() == 1);
    CheckHas(esc.diagnostics[0].message, "tui.editor_padding_x");
    wu(R"({"tui":{"show_cache_miss_notices":true,"markdown":{"mermaid":"streaming"}}})");
    const auto removed_keys = ld(false);
    CHECK(HasDiag(removed_keys.diagnostics, Sev::kWarning,
                  "tui.show_cache_miss_notices"));
    CHECK(HasDiag(removed_keys.diagnostics, Sev::kWarning,
                  "tui.markdown.mermaid"));
    wu(R"({"http_idle_timeout_ms":"disabled"})");
    CHECK(
        HasDiag(ld(false).diagnostics, Sev::kWarning, "http_idle_timeout_ms"));
  }

  SUBCASE("persists the complete snake_case configuration contract") {
    UserSettingsPatch p{};
    p.default_provider = "anthropic";
    p.default_model = "anthropic/claude-sonnet-4-5";
    p.theme = "dark";
    p.default_thinking = "medium";
    p.quiet_startup = "header";
    p.default_project_trust = DPT::kAsk;
    p.double_escape_action = "tree";
    p.tree_filter_mode = "default";
    p.tui_mode = "fullscreen";
    p.fullscreen_exit_output = "transcript";
    p.fullscreen_scrollbar = "auto";
    p.fullscreen_copy_on_select = true;
    p.fullscreen_wheel_scroll_lines = "3";
    p.hide_thinking_block = false;
    p.steering_mode = QueueDeliveryMode::kOneAtATime;
    p.follow_up_mode = QueueDeliveryMode::kAll;
    p.auto_compaction_enabled = true;
    p.auto_retry_enabled = true;
    p.show_images = true;
    p.image_width_cells = 60;
    p.auto_resize_images = true;
    p.block_images = false;
    p.editor_padding_x = 1;
    p.output_pad = 1;
    p.autocomplete_max_visible = 5;
    p.show_hardware_cursor = false;
    p.clear_on_shrink = false;
    p.show_terminal_progress = true;
    p.enabled_models = std::vector<std::string>{"anthropic/claude-sonnet-4-5"};
    p.providers["local_gateway"] = {
        .protocol = "openai_chat_completions",
        .base_url = "http://127.0.0.1:4000/v1",
        .api_key_env = "LOCAL_GATEWAY_KEY",
        .extra_headers = {{"x_custom_header", "value"}},
        .models = {{.id = "gw-pro",
                    .name = "Gateway Pro",
                    .context_window = 200000,
                    .max_output_tokens = 16384,
                    .input_modalities = {"text", "image"},
                    .reasoning_levels =
                        std::vector<std::string>{"low", "high", "xhigh"},
                    .pricing = DeclaredModelPricingConfig{
                        .input_per_million = 3.0,
                        .output_per_million = 15.0,
                        .cache_read_per_million = 0.3,
                        .cache_write_per_million = 3.75,
                        .cache_write_1h_per_million = 6.0}}}};
    REQUIRE(UpdateUserSettings(cdir, p).has_value());
    const auto saved = ReadFile(ucfg);
    CheckPersistedJson(
        saved,
        R"({"default_model":"anthropic/claude-sonnet-4-5","default_thinking":"medium","default_project_trust":"ask","steering_mode":"one_at_a_time","follow_up_mode":"all","compaction":{"enabled":true},"retry":{"enabled":true},"enabled_models":["anthropic/claude-sonnet-4-5"],"tui":{"default_provider":"anthropic","theme":"dark","quiet_startup":"header","double_escape_action":"tree","tree_filter_mode":"default","mode":"fullscreen","fullscreen_exit_output":"transcript","fullscreen_scrollbar":"auto","fullscreen_copy_on_select":true,"fullscreen_wheel_scroll_lines":3,"hide_thinking_block":false,"editor_padding_x":1,"output_pad":1,"autocomplete_max_visible":5,"show_hardware_cursor":false,"terminal":{"show_images":true,"image_width_cells":60,"clear_on_shrink":false,"show_terminal_progress":true},"images":{"auto_resize":true,"block_images":false}},"providers":{"local_gateway":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","api_key_env":"LOCAL_GATEWAY_KEY","extra_headers":{"x_custom_header":"value"},"models":[{"id":"gw-pro","name":"Gateway Pro","context_window":200000,"max_output_tokens":16384,"input_modalities":["text","image"],"reasoning_levels":["low","high","xhigh"],"pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75,"cache_write_1h_per_million":6.0}}]}}})");
    AssertJsonSnakeCase("config.json", saved);
  }

  SUBCASE("loads, merges, and sanitizes shell_path and shell_command_prefix") {
    wu(R"({"shell_path":"/bin/sh","shell_command_prefix":"export MY_PREFIX=user"})");
    const auto user_only = ld(false);
    CHECK(user_only.diagnostics.empty());
    CHECK(user_only.merged.shell_path == std::optional<std::string>{"/bin/sh"});
    CHECK(user_only.merged.shell_command_prefix ==
          std::optional<std::string>{"export MY_PREFIX=user"});

    wp(R"({"shell_command_prefix":"export MY_PREFIX=project"})");
    const auto merged = ld(true);
    CHECK(merged.diagnostics.empty());
    CHECK(merged.merged.shell_path == std::optional<std::string>{"/bin/sh"});
    CHECK(merged.merged.shell_command_prefix ==
          std::optional<std::string>{"export MY_PREFIX=project"});

    wu(R"({"shell_path":"   ","shell_command_prefix":""})");
    const auto sanitized = ld(false);
    CHECK(sanitized.diagnostics.empty());
    CHECK_FALSE(sanitized.merged.shell_path.has_value());
    CHECK_FALSE(sanitized.merged.shell_command_prefix.has_value());
  }
}

TEST_CASE("Project Trust: hierarchy, overrides, lock contention, malformed") {
  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir(), parent = env.Root() + "/repos",
                    proj = parent + "/app";
  CreateDirectories(proj);

  CHECK_FALSE(ResolveProjectTrust({.cwd = proj, .config_dir = cdir})
                  .has_trust_requiring_resources);
  WriteFileWithParents(env.HomeDir() + "/.agents/skills/u/SKILL.md",
                       "---\ndescription: u\n---\nb");
  CHECK_FALSE(ResolveProjectTrust({.cwd = env.HomeDir(), .config_dir = cdir})
                  .has_trust_requiring_resources);
  WriteFileWithParents(proj + "/.pike/config.json",
                       R"({"default_model":"gpt-5"})");
  const auto headless_trust =
      ResolveProjectTrust({.cwd = proj, .config_dir = cdir, .has_ui = false});
  CHECK(headless_trust.has_trust_requiring_resources);
  CHECK_FALSE(headless_trust.trusted);
  CHECK(headless_trust.state == "undecided");
  CHECK(headless_trust.detected_local_resources ==
        std::vector<std::string>{".pike/config.json"});

  struct TC {
    std::string_view lbl;
    ResolveProjectTrustOptions opts;
    bool exp;
  };
  CHECK_FALSE(ParseDefaultProjectTrust("always").has_value());
  for (const auto& tc : {TC{"headless",
                            {.cwd = proj, .config_dir = cdir, .has_ui = false},
                            false},
                         TC{"ov true",
                            {.cwd = proj,
                             .config_dir = cdir,
                             .trust_override = true,
                             .default_project_trust = DPT::kNever},
                            true},
                         TC{"ov false",
                            {.cwd = proj,
                             .config_dir = cdir,
                             .trust_override = false,
                             .default_project_trust = DPT::kAsk},
                            false}}) {
    CAPTURE(tc.lbl);
    CHECK(ResolveProjectTrust(tc.opts).trusted == tc.exp);
  }

  ProjectTrustStore store{cdir};
  REQUIRE(store.Set(parent, TrustDecision::kTrusted).has_value());
  CHECK(ResolveProjectTrust({.cwd = proj,
                             .config_dir = cdir,
                             .default_project_trust = DPT::kNever})
            .trusted);
  REQUIRE(store.Set(proj, TrustDecision::kUntrusted).has_value());
  CHECK_FALSE(
      ResolveProjectTrust(
          {.cwd = proj, .config_dir = cdir, .default_project_trust = DPT::kAsk})
          .trusted);
  REQUIRE(store.Set(proj, TrustDecision::kUndecided).has_value());
  CHECK(ResolveProjectTrust({.cwd = proj, .config_dir = cdir}).trusted);
  CheckDirectoryHasPersistedFileWithoutTempArtifacts(cdir, store.path());

  const std::string cp = CanonicalPath(proj);
  WriteFileWithParents(store.path(), "{\"" + cp + "\": null}\n");
  const auto und = store.Get(proj);
  REQUIRE(und.has_value());
  CHECK(*und == TrustDecision::kUndecided);
  WriteFileWithParents(store.path(), "{\"" + cp + "\": \"yes\"}\n");
  CheckErr(store.Get(proj), ErrorCode::kParseError);
  WriteFileWithParents(store.path(), "{\"" + cp + "\": true}\n");
  {
    auto lock = AdvisoryFileLock::Acquire(
        store.path() + ".lock", {.exclusive = true, .label = "test lock"});
    REQUIRE(lock.has_value());
    CHECK(store.Get(proj) == TrustDecision::kTrusted);
    CheckErr(store.Set(proj, TrustDecision::kUntrusted), ErrorCode::kIoError);
  }
  const auto after = store.Get(proj);
  REQUIRE(after.has_value());
  CHECK(*after == TrustDecision::kTrusted);
}

TEST_CASE("Context, Skills, Prompts, Themes, and ResourceLoader discovery") {
  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir(), repo = env.Root() + "/repo",
                    sub = repo + "/pkg";
  CreateDirectories(repo + "/.git");
  env.TrustProject(TrustDecision::kTrusted, repo);
  auto context = [](const std::string& cwd, const std::string& config_dir) {
    auto result =
        ResourceLoader({.cwd = cwd, .config_dir = config_dir}).Reload();
    REQUIRE(result.has_value());
    return std::move(result->context_files);
  };

  SUBCASE("Context Files nearest overrides and system prompt section diff") {
    WriteFileWithParents(cdir + "/AGENTS.md", "global");
    WriteFileWithParents(repo + "/CLAUDE.md", "claude");
    WriteFileWithParents(repo + "/AGENTS.md", "root");
    WriteFileWithParents(sub + "/AGENTS.md", "sub");
    WriteFileWithParents(sub + "/AGENTS.override.md", "sub-override");
    const auto files = context(sub, cdir);
    REQUIRE(files.size() == 3);
    CHECK(files[0].content == "global");
    CHECK(files[1].content == "root");
    CHECK(files[2].content == "sub-override");
    const auto base_sections = BuildSystemPromptSections(
        {.append_system_prompt = "v1", .cwd = sub, .context_files = files});
    const auto with_tools = BuildSystemPromptSections(
        {.selected_tools = {"read", "edit", "bash"}, .cwd = sub});
    const auto rules_it = std::ranges::find_if(
        with_tools, [](const auto& s) { return s.name == "rules"; });
    REQUIRE(rules_it != with_tools.end());
    CheckHas(rules_it->text, "Batch independent tool calls in parallel");
    const auto d = DiffSystemPromptSections(
        base_sections, BuildSystemPromptSections({.append_system_prompt = "v2",
                                                  .cwd = sub,
                                                  .context_files = files}));
    REQUIRE(d.size() == 1);
    CHECK(d[0].name == "addendum");
  }

  SUBCASE("Model identity section formats name, id, and provider") {
    const auto none = BuildSystemPromptSections({.cwd = sub});
    CHECK(std::ranges::find(none, "model", &SystemPromptSection::name) ==
          none.end());

    const auto full = BuildSystemPromptSections({
        .model_name = "Claude Sonnet 4",
        .model_id = "claude-sonnet-4",
        .model_provider = "anthropic",
        .cwd = sub,
    });
    const auto full_it =
        std::ranges::find(full, "model", &SystemPromptSection::name);
    REQUIRE(full_it != full.end());
    CHECK(full_it->text ==
          "<model>\nYou are powered by the model Claude Sonnet 4 (id: "
          "claude-sonnet-4, provider: anthropic).\n</model>");

    const auto same = BuildSystemPromptSections({
        .model_name = "gpt-5",
        .model_id = "gpt-5",
        .model_provider = "openai",
        .cwd = sub,
    });
    const auto same_it =
        std::ranges::find(same, "model", &SystemPromptSection::name);
    REQUIRE(same_it != same.end());
    CHECK(same_it->text ==
          "<model>\nYou are powered by the model gpt-5 (provider: "
          "openai).\n</model>");

    const auto id_only = BuildSystemPromptSections({
        .model_id = "gemini-2.5-pro",
        .model_provider = "google",
        .cwd = sub,
    });
    const auto id_it =
        std::ranges::find(id_only, "model", &SystemPromptSection::name);
    REQUIRE(id_it != id_only.end());
    CHECK(id_it->text ==
          "<model>\nYou are powered by the model gemini-2.5-pro (provider: "
          "google).\n</model>");

    const auto delta = DiffSystemPromptSections(full, same);
    REQUIRE(delta.size() == 1U);
    CHECK(delta[0].name == "model");
  }

  SUBCASE("Context file discovery deduplicates symlinked dirs and files") {
    const std::string real_repo = env.Root() + "/real-repo";
    const std::string real_sub = real_repo + "/pkg";
    CreateDirectories(real_sub);
    env.TrustProject(TrustDecision::kTrusted, real_repo);
    WriteFileWithParents(real_repo + "/AGENTS.md", "shared-instructions");

    // 1. Symlinked config dir pointing to real_repo.
    const std::string sym_cfg = env.Root() + "/sym-config-dir";
    REQUIRE(::symlink(real_repo.c_str(), sym_cfg.c_str()) == 0);
    const auto from_sym_cfg = context(real_sub, sym_cfg);
    REQUIRE(from_sym_cfg.size() == 1U);
    CHECK(from_sym_cfg[0].content == "shared-instructions");

    // 2. Separate config dir with symlinked AGENTS.md pointing to
    //    real_repo/AGENTS.md, plus sub/CLAUDE.md symlinked to the same file.
    const std::string sep_cfg = env.Root() + "/sep-config-dir";
    CreateDirectories(sep_cfg);
    REQUIRE(::symlink((real_repo + "/AGENTS.md").c_str(),
                      (sep_cfg + "/AGENTS.md").c_str()) == 0);
    REQUIRE(::symlink((real_repo + "/AGENTS.md").c_str(),
                      (real_sub + "/CLAUDE.md").c_str()) == 0);
    const auto from_sym_files = context(real_sub, sep_cfg);
    REQUIRE(from_sym_files.size() == 1U);
    CHECK(from_sym_files[0].content == "shared-instructions");
  }

  SUBCASE("Bash fallback yields when any native search tool is selected") {
    auto rules = [](std::vector<std::string> selected_tools,
                    bool has_direct_mcp = false) {
      const auto sections = BuildSystemPromptSections(
          {.selected_tools = std::move(selected_tools),
           .has_direct_mcp_tools = has_direct_mcp});
      const auto it =
          std::ranges::find(sections, "rules", &SystemPromptSection::name);
      REQUIRE(it != sections.end());
      return it->text;
    };
    const auto bash_only = rules({"bash", "unregistered"});
    const auto with_grep = rules({"bash", "grep"});
    const auto with_find = rules({"bash", "find"});
    const auto with_ls = rules({"bash", "ls"});
    const auto with_both = rules({"bash", "grep", "find"});
    CheckHas(bash_only, "Use bash for file operations like ls, rg, find");
    CheckLacks(with_grep, "Use bash for file operations like ls, rg, find");
    CheckHas(with_grep, "Prefer grep over bash for searching file contents");
    CheckLacks(with_find, "Use bash for file operations like ls, rg, find");
    CheckHas(with_find, "Prefer find over bash for finding files");
    CheckLacks(with_ls, "Use bash for file operations like ls, rg, find");
    CheckHas(with_both,
             "Prefer grep and find over bash for searching file contents and "
             "finding files");
    const auto with_codemode = rules({"bash", "codemode"});
    CheckHas(with_codemode,
             "Batch independent tool calls in parallel in one turn, and chain "
             "related build and test commands in a single bash call");
    const auto with_codemode_no_bash = rules({"read", "codemode"});
    CheckHas(with_codemode_no_bash,
             "- Batch independent tool calls in parallel in one turn\n");
    CheckLacks(with_both, "MCP server tools are available under");
    CheckHas(
        rules({"bash"}, /*has_direct_mcp=*/true),
        "MCP server tools are available under mcp__<server>__<tool> names");
  }

  SUBCASE(
      "System prompt preamble, tool-driven guidelines, hidden tools, and "
      "conditional bash batching") {
    auto find_section =
        [](const std::vector<SystemPromptSection>& sections,
           std::string_view name) -> std::optional<std::string> {
      const auto it =
          std::ranges::find(sections, name, &SystemPromptSection::name);
      if (it == sections.end()) return std::nullopt;
      return it->text;
    };

    const std::vector<Skill> sample_skills{{
        .name = "review",
        .description = "Code review checklist",
        .file_path = sub + "/.pike/skills/review/SKILL.md",
        .base_dir = sub + "/.pike/skills/review",
    }};

    // Preamble omits implementation-language bias; batching without bash omits
    // bash-chaining clause; tool_guidelines flow only from declared tools.
    const auto no_bash = BuildSystemPromptSections({
        .selected_tools = {"read", "edit"},
        .tool_snippets = {{"read", "Read files"}, {"edit", "Edit files"}},
        .tool_guidelines =
            {{"read", {"Use read to examine files instead of cat or sed."}},
             {"edit",
              {"Use edit for targeted changes. Batch changes to one file in a "
               "single call."}},
             {"bash",
              {"You can inspect PIKE_* environment variables for current model "
               "and session details."}}},
        .cwd = sub,
        .skills = sample_skills,
    });
    const auto preamble = find_section(no_bash, "preamble");
    REQUIRE(preamble.has_value());
    CHECK(*preamble ==
          "You are a coding assistant running inside pike, a coding agent "
          "harness. Help users inspect files, run commands, and modify code.");
    CHECK(preamble->find("C++23") == std::string::npos);

    const auto no_bash_rules = find_section(no_bash, "rules");
    REQUIRE(no_bash_rules.has_value());
    CheckHas(*no_bash_rules,
             "Use read to examine files instead of cat or sed.");
    CheckHas(*no_bash_rules,
             "Use edit for targeted changes. Batch changes to one file in a "
             "single call.");
    CheckHas(*no_bash_rules,
             "- Batch independent tool calls in parallel in one turn\n");
    CHECK(no_bash_rules->find("bash") == std::string::npos);
    CHECK(no_bash_rules->find("PIKE_*") == std::string::npos);

    const auto no_bash_skills = find_section(no_bash, "skills");
    REQUIRE(no_bash_skills.has_value());
    CheckHas(*no_bash_skills, "Use the read tool to load a skill's file");

    // Hidden tools are omitted from <tools> and <rules>, while hidden
    // read/bash still preserve <skills> with the indirect reader wording.
    const auto hidden_readers = BuildSystemPromptSections({
        .selected_tools = {"read", "bash", "edit", "codemode"},
        .hidden_tools = {"read", "bash", "edit"},
        .tool_snippets = {{"read", "Read files"},
                          {"bash", "Run commands"},
                          {"codemode", "Run JS in sandbox"}},
        .tool_guidelines =
            {{"read", {"Use read to examine files instead of cat or sed."}},
             {"bash", {"You can inspect PIKE_* environment variables."}},
             {"codemode",
              {"Use codemode to batch independent tool calls "
               "(Promise.allSettled), chain them, or filter large output, "
               "instead of many separate calls."}}},
        .cwd = sub,
        .skills = sample_skills,
    });
    const auto hidden_tools_sec = find_section(hidden_readers, "tools");
    REQUIRE(hidden_tools_sec.has_value());
    CheckHas(*hidden_tools_sec, "- codemode: Run JS in sandbox");
    CHECK(hidden_tools_sec->find("- read:") == std::string::npos);
    CHECK(hidden_tools_sec->find("- bash:") == std::string::npos);

    const auto hidden_rules_sec = find_section(hidden_readers, "rules");
    REQUIRE(hidden_rules_sec.has_value());
    CheckHas(*hidden_rules_sec,
             "Use codemode to batch independent tool calls "
             "(Promise.allSettled)");
    CHECK(hidden_rules_sec->find("cat or sed") == std::string::npos);
    CHECK(hidden_rules_sec->find("PIKE_*") == std::string::npos);
    CHECK(hidden_rules_sec->find("Use bash for file operations") ==
          std::string::npos);
    CHECK(hidden_rules_sec->find("single bash call") == std::string::npos);

    const auto hidden_skills_sec = find_section(hidden_readers, "skills");
    REQUIRE(hidden_skills_sec.has_value());
    CheckHas(*hidden_skills_sec,
             "Load a skill's file when the task matches its description.");
    CHECK(hidden_skills_sec->find("Use the read tool") == std::string::npos);
    CHECK(hidden_skills_sec->find("Use bash to load") == std::string::npos);

    // When neither read nor bash is selected at all, <skills> is omitted.
    const auto no_readers = BuildSystemPromptSections({
        .selected_tools = {"edit", "write"},
        .cwd = sub,
        .skills = sample_skills,
    });
    CHECK_FALSE(find_section(no_readers, "skills").has_value());

    // When bash is declared alongside another tool, batching rule mentions bash
    // command chaining.
    const auto with_bash = BuildSystemPromptSections({
        .selected_tools = {"read", "bash"},
        .cwd = sub,
    });
    const auto with_bash_rules = find_section(with_bash, "rules");
    REQUIRE(with_bash_rules.has_value());
    CheckHas(*with_bash_rules,
             "Batch independent tool calls in parallel in one turn, and chain "
             "related build and test commands in a single bash call");
  }

  SUBCASE("Skills and Prompt Templates trust gating, expansion, and reload") {
    WriteFileWithParents(cdir + "/skills/u/SKILL.md",
                         "---\nname: u\ndescription: U\n---\nUB");
    WriteFileWithParents(cdir + "/skills/hidden-skill/SKILL.md",
                         "---\nname: hidden-skill\ndescription: "
                         "H\ndisable-model-invocation: true\n---\nHB");
    WriteFileWithParents(sub + "/.pike/skills/p/SKILL.md",
                         "---\nname: p\ndescription: P\n---\nPB");
    WriteFileWithParents(repo + "/.agents/skills/a/SKILL.md",
                         "---\nname: a\ndescription: A\n---\nAB");
    const auto us =
        LoadSkills({.cwd = sub, .config_dir = cdir, .include_defaults = true});
    CHECK(us.skills.size() == 2);
    const auto catalog = BuildSkillCatalog(
        {.selected_tools = {"read"}, .cwd = sub, .skills = us.skills});
    REQUIRE(catalog.entries.size() == 1);
    CheckLacks(catalog.entries[0].name, "hidden-skill");
    CheckHas(catalog.instructions, "does not need to be loaded again");
    const auto trust = ResolveProjectTrust({.cwd = sub, .config_dir = cdir});
    const auto ts = LoadSkills({.cwd = sub,
                                .config_dir = cdir,
                                .project_dirs = trust.project_dirs,
                                .include_defaults = true});
    CHECK(ts.skills.size() == 4);
    const auto p_it = std::ranges::find(ts.skills, "p", &Skill::name);
    REQUIRE(p_it != ts.skills.end());
    const auto expanded_p = ExpandSkillBlock(*p_it);
    REQUIRE(expanded_p.has_value());
    CheckHas(*expanded_p, "PB");

    WriteFileWithParents(
        cdir + "/prompts/rev.md",
        "---\ndescription: R\n---\nReview $1 ${2:-ok} $ARGUMENTS ${@:2}");
    WriteFileWithParents(sub + "/.pike/prompts/dep.md", "Deploy $1");
    const auto tmpls = LoadPromptTemplates({.cwd = sub,
                                            .config_dir = cdir,
                                            .project_trusted = true,
                                            .include_defaults = true});
    REQUIRE(tmpls.templates.size() == 2);
    CHECK(ExpandPromptTemplate(R"(/rev "$2" sec)", tmpls.templates) ==
          "Review $2 sec $2 sec sec");

    WriteFileWithParents(cdir + "/extra-skills/ue/SKILL.md",
                         "---\ndescription: UE\n---\nb");
    WriteFileWithParents(sub + "/.pike/extra-skills/pe/SKILL.md",
                         "---\ndescription: PE\n---\nb");
    env.WriteUserConfig(R"({"skill_dirs":["extra-skills"]})");
    env.WriteProjectConfig(
        R"({"default_model":"proj-m","skill_dirs":["extra-skills"]})", sub);
    env.TrustProject(TrustDecision::kUndecided, repo);
    ResourceLoader loader({.cwd = sub, .config_dir = cdir});
    auto s1 = loader.Reload();
    REQUIRE(s1.has_value());
    CHECK_FALSE(s1->trust.trusted);
    CHECK_FALSE(s1->settings.merged.default_model.has_value());
    env.TrustProject(TrustDecision::kTrusted, sub);
    auto s2 = loader.Reload();
    REQUIRE(s2.has_value());
    CHECK(s2->trust.trusted);
    CHECK(s2->settings.merged.default_model ==
          std::optional<std::string>{"proj-m"});
    CHECK(std::ranges::any_of(s2->skills,
                              [](const auto& s) { return s.name == "ue"; }));
    CHECK(std::ranges::any_of(s2->skills,
                              [](const auto& s) { return s.name == "pe"; }));
  }

  SUBCASE("precedence, collisions, symlink dedup, and missing/invalid paths") {
    const std::string proj = env.Root() + "/proj";
    CreateDirectories(proj);
    WriteFileWithParents(proj + "/.pike/skills/shared/SKILL.md",
                         "---\nname: shared\ndescription: project\n---\nP");
    WriteFileWithParents(cdir + "/skills/shared/SKILL.md",
                         "---\nname: shared\ndescription: user\n---\nU");
    WriteFileWithParents(env.Root() + "/extra/explicit-only/SKILL.md",
                         "---\nname: explicit-only\ndescription: E\n---\nE");
    WriteFileWithParents(env.Root() + "/not-md.txt", "hello");
    CreateDirectories(env.Root() + "/sym-skills");
    REQUIRE(::symlink((proj + "/.pike/skills/shared/SKILL.md").c_str(),
                      (env.Root() + "/sym-skills/dup.md").c_str()) == 0);

    const auto project_dirs =
        ResolveProjectTrust(
            {.cwd = proj, .config_dir = cdir, .trust_override = true})
            .project_dirs;
    const auto sk =
        LoadSkills({.cwd = proj,
                    .config_dir = cdir,
                    .project_dirs = project_dirs,
                    .include_defaults = true,
                    .settings_skill_paths = {env.Root() + "/missing-settings",
                                             env.Root() + "/not-md.txt",
                                             env.Root() + "/sym-skills"},
                    .explicit_skill_paths = {env.Root() + "/missing-explicit",
                                             env.Root() + "/extra"}});
    REQUIRE(sk.skills.size() == 2);
    CHECK(sk.skills[0].name == "shared");
    CHECK(sk.skills[0].description == "project");
    CHECK(sk.skills[0].scope == ResourceScope::kProject);
    CHECK(sk.skills[1].name == "explicit-only");
    CheckResDiags(sk.diagnostics, "skill", "Skill", "skill", "shared",
                  proj + "/.pike/skills/shared/SKILL.md",
                  cdir + "/skills/shared/SKILL.md");

    const auto exp =
        LoadSkills({.cwd = proj,
                    .config_dir = cdir,
                    .project_dirs = project_dirs,
                    .include_defaults = false,
                    .settings_skill_paths = {env.Root() + "/missing-settings"},
                    .explicit_skill_paths = {env.Root() + "/extra"}});
    REQUIRE(exp.skills.size() == 1);
    CHECK(exp.skills[0].name == "explicit-only");
    CHECK(exp.diagnostics.empty());

    WriteFileWithParents(proj + "/.pike/prompts/deploy.md", "Project deploy");
    WriteFileWithParents(cdir + "/prompts/deploy.md", "User deploy");
    const auto pr = LoadPromptTemplates(
        {.cwd = proj,
         .config_dir = cdir,
         .project_trusted = true,
         .include_defaults = true,
         .settings_prompt_paths = {env.Root() + "/missing-settings",
                                   env.Root() + "/not-md.txt"},
         .explicit_prompt_paths = {env.Root() + "/missing-explicit"}});
    REQUIRE(pr.templates.size() == 1);
    CHECK(pr.templates[0].name == "deploy");
    CHECK(pr.templates[0].content == "Project deploy");
    CheckResDiags(pr.diagnostics, "prompt", "Prompt template",
                  "prompt template", "/deploy",
                  proj + "/.pike/prompts/deploy.md",
                  cdir + "/prompts/deploy.md");

    WriteFileWithParents(proj + "/.pike/themes/solar.json",
                         R"({"name":"solar","colors":{}})");
    WriteFileWithParents(cdir + "/themes/custom.json",
                         R"({"name":"solar","colors":{}})");
    WriteFileWithParents(cdir + "/themes/stem-only.json", R"({"colors":{}})");
    WriteFileWithParents(cdir + "/themes/broken.json", "{ bad");
    WriteFileWithParents(env.Root() + "/not-json.txt", "hello");
    ResourceLoader rl(
        {.cwd = proj,
         .config_dir = cdir,
         .project_trust_override = true,
         .additional_theme_paths = {env.Root() + "/missing-theme",
                                    env.Root() + "/not-json.txt"}});
    const auto snap = rl.Reload();
    REQUIRE(snap.has_value());
    REQUIRE(snap->themes.size() == 2);
    CHECK(snap->themes[0].name == "solar");
    CHECK(snap->themes[0].file_path == proj + "/.pike/themes/solar.json");
    CHECK(snap->themes[1].name == "stem-only");
    for (const auto& [sev, msg] :
         std::initializer_list<std::pair<Sev, std::string_view>>{
             {Sev::kWarning, "invalid theme JSON"},
             {Sev::kError, "Theme path does not exist"},
             {Sev::kWarning, "theme path is not a json file"}}) {
      CAPTURE(msg);
      CHECK(HasDiag(snap->diagnostics, sev, msg, "theme"));
    }
    CHECK(std::ranges::any_of(snap->diagnostics, [&](const auto& d) {
      return d.scope == "theme" && d.severity == Sev::kCollision &&
             d.message == "name \"solar\" collision" &&
             d.collision.has_value() &&
             d.collision->winner_path == proj + "/.pike/themes/solar.json" &&
             d.collision->loser_path == cdir + "/themes/custom.json";
    }));
  }

  SUBCASE("respects .gitignore and .ignore for skills, prompts, and themes") {
    const std::string ig_repo = env.Root() + "/ignored-repo";
    CreateDirectories(ig_repo + "/.git");
    // Workspace-level .gitignore ignores draft dirs, *.draft.md, and wip-theme.
    // Even if .pike/ is listed, explicit resource dirs under .pike/ still scan
    // their non-ignored entries.
    WriteFileWithParents(ig_repo + "/.gitignore",
                         ".pike/\ndraft-skill/\n*.draft.md\nwip-theme.json\n");

    // Skills: kept, ignored by workspace .gitignore, ignored by local .ignore,
    // and un-ignored by negation rule.
    WriteFileWithParents(ig_repo + "/.pike/skills/kept/SKILL.md",
                         "---\nname: kept\ndescription: kept skill\n---\nbody");
    WriteFileWithParents(
        ig_repo + "/.pike/skills/draft-skill/SKILL.md",
        "---\nname: draft-skill\ndescription: ignored dir\n---\nbody");
    WriteFileWithParents(
        ig_repo + "/.pike/skills/local-ignored/SKILL.md",
        "---\nname: local-ignored\ndescription: local ignore\n---\nbody");
    WriteFileWithParents(
        ig_repo + "/.pike/skills/keep-root.md",
        "---\nname: keep-root\ndescription: kept root md\n---\nbody");
    WriteFileWithParents(
        ig_repo + "/.pike/skills/skip-root.draft.md",
        "---\nname: skip-root\ndescription: ignored root md\n---\nbody");
    WriteFileWithParents(
        ig_repo + "/.pike/skills/re-included.draft.md",
        "---\nname: re-included\ndescription: negated ignore\n---\nbody");
    WriteFileWithParents(ig_repo + "/.pike/skills/.ignore",
                         "local-ignored/\n!re-included.draft.md\n");

    // Prompts: kept, ignored by workspace .gitignore, ignored by local .ignore.
    WriteFileWithParents(ig_repo + "/.pike/prompts/good.md", "Good prompt");
    WriteFileWithParents(ig_repo + "/.pike/prompts/wip.draft.md",
                         "Draft prompt");
    WriteFileWithParents(ig_repo + "/.pike/prompts/scratch.md",
                         "Scratch prompt");
    WriteFileWithParents(ig_repo + "/.pike/prompts/.ignore", "scratch.md\n");

    // Themes: kept, ignored by workspace .gitignore, ignored by local
    // .gitignore.
    WriteFileWithParents(ig_repo + "/.pike/themes/active.json",
                         R"({"name":"active","colors":{}})");
    WriteFileWithParents(ig_repo + "/.pike/themes/wip-theme.json",
                         R"({"name":"wip-theme","colors":{}})");
    WriteFileWithParents(ig_repo + "/.pike/themes/hidden.json",
                         R"({"name":"hidden","colors":{}})");
    WriteFileWithParents(ig_repo + "/.pike/themes/.gitignore", "hidden.json\n");

    ResourceLoader rl(
        {.cwd = ig_repo, .config_dir = cdir, .project_trust_override = true});
    const auto snap = rl.Reload();
    REQUIRE(snap.has_value());

    std::vector<std::string> skill_names;
    for (const auto& s : snap->skills) skill_names.push_back(s.name);
    CHECK(std::ranges::contains(skill_names, "kept"));
    CHECK(std::ranges::contains(skill_names, "keep-root"));
    CHECK(std::ranges::contains(skill_names, "re-included"));
    CHECK_FALSE(std::ranges::contains(skill_names, "draft-skill"));
    CHECK_FALSE(std::ranges::contains(skill_names, "local-ignored"));
    CHECK_FALSE(std::ranges::contains(skill_names, "skip-root"));

    std::vector<std::string> prompt_names;
    for (const auto& p : snap->prompt_templates) prompt_names.push_back(p.name);
    CHECK(prompt_names == std::vector<std::string>{"good"});

    std::vector<std::string> theme_names;
    for (const auto& t : snap->themes) theme_names.push_back(t.name);
    CHECK(theme_names == std::vector<std::string>{"active"});
  }

  SUBCASE(
      "skill frontmatter metadata and Headless Slash Command Registry "
      "precedence and collisions") {
    TempDir ws_dir;
    const std::string ws = ws_dir.Path();
    WriteFileWithParents(
        ws + "/.pike/skills/rich-skill/SKILL.md",
        "---\nname: rich-skill\ndescription: Full description\n"
        "display-name: Rich Skill\nshort-description: Short summary\n"
        "user-invocable: true\n---\nRich body");
    WriteFileWithParents(ws + "/.pike/skills/internal-only/SKILL.md",
                         "---\nname: internal-only\ndescription: Model only\n"
                         "user-invocable: false\n---\nInternal body");
    // Prompt template colliding with built-in `/compact` (must be shadowed!).
    WriteFileWithParents(ws + "/.pike/prompts/compact.md",
                         "---\ndescription: Shadowed compact\n---\nFake");
    // Prompt template colliding with user-invocable skill `rich-skill`.
    WriteFileWithParents(ws + "/.pike/prompts/rich-skill.md",
                         "---\ndescription: Template named rich-skill\n"
                         "argument-hint: <target>\n---\nRun on $1");
    // Prompt template colliding with non-user-invocable skill `internal-only`
    // (must NOT emit a skill collision warning).
    WriteFileWithParents(ws + "/.pike/prompts/internal-only.md",
                         "---\ndescription: Safe template\n---\nSafe body");

    ResourceLoader rl(
        {.cwd = ws, .config_dir = cdir, .project_trust_override = true});
    const auto snap = rl.Reload();
    REQUIRE(snap.has_value());

    const auto rich =
        std::ranges::find(snap->skills, "rich-skill", &Skill::name);
    REQUIRE(rich != snap->skills.end());
    CHECK(rich->display_name == "Rich Skill");
    CHECK(rich->short_description == "Short summary");
    CHECK(rich->user_invocable);

    const auto internal =
        std::ranges::find(snap->skills, "internal-only", &Skill::name);
    REQUIRE(internal != snap->skills.end());
    CHECK_FALSE(internal->user_invocable);

    // Built-in commands take strict precedence and expose input_hint/source.
    REQUIRE(snap->slash_commands.size() == 5U);
    CHECK(snap->slash_commands[0].name == "compact");
    CHECK(snap->slash_commands[0].source == "builtin");
    CHECK(snap->slash_commands[0].input_hint ==
          std::optional<std::string>{"[instructions]"});
    CHECK(snap->slash_commands[1].name == "trust");
    CHECK(snap->slash_commands[1].source == "builtin");
    CHECK(snap->slash_commands[2].name == "reload");
    CHECK(snap->slash_commands[2].source == "builtin");

    // Shadowed `compact` template is omitted from slash_commands; non-shadowed
    // templates appear with `source == "template"`.
    int compact_count = 0;
    bool saw_rich_tmpl = false;
    for (const auto& cmd : snap->slash_commands) {
      if (cmd.name == "compact") ++compact_count;
      if (cmd.name == "rich-skill") {
        saw_rich_tmpl = true;
        CHECK(cmd.source == "template");
        CHECK(cmd.input_hint == std::optional<std::string>{"<target>"});
      }
    }
    CHECK(compact_count == 1);
    CHECK(saw_rich_tmpl);

    // Diagnostics report built-in shadowing and user-invocable skill collision,
    // but NOT the non-user-invocable skill.
    bool saw_builtin_diag = false;
    bool saw_skill_diag = false;
    bool saw_internal_diag = false;
    for (const auto& d : snap->diagnostics) {
      if (d.scope != "command") continue;
      if (d.message.find("shadowed by built-in command '/compact'") !=
          std::string::npos) {
        saw_builtin_diag = true;
      }
      if (d.message.find("collides with user-invocable skill 'rich-skill'") !=
          std::string::npos) {
        saw_skill_diag = true;
      }
      if (d.message.find("internal-only") != std::string::npos) {
        saw_internal_diag = true;
      }
    }
    CHECK(saw_builtin_diag);
    CHECK(saw_skill_diag);
    CHECK_FALSE(saw_internal_diag);
  }
}
