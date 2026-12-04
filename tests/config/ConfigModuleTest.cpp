#include "JsonContractChecks.hpp"
#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/FileLock.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

using pike::test::CheckDirectoryHasPersistedFileWithoutTempArtifacts;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::WriteFileWithParents;
namespace fs = std::filesystem;

void CreateDirectories(const fs::path& path) {
  std::error_code ec;
  fs::create_directories(path, ec);
  REQUIRE_FALSE(ec);
}

std::string CanonicalPath(const fs::path& path) {
  std::error_code ec;
  auto resolved = fs::canonical(path, ec);
  REQUIRE_FALSE(ec);
  return resolved.string();
}

}  // namespace

TEST_CASE(
    "AgentPaths resolves XDG/PIKE directories and canonicalizes workspace "
    "paths") {
  SUBCASE("XDG, PIKE_AGENT_DIR, PIKE_*_DIR, and explicit override precedence") {
    TempDir tmp;
    ScopedEnv cfg_e{"PIKE_CONFIG_DIR"}, data_e{"PIKE_DATA_DIR"},
        state_e{"PIKE_STATE_DIR"}, agent_e{"PIKE_AGENT_DIR"},
        xc{"XDG_CONFIG_HOME"}, xd{"XDG_DATA_HOME"}, xs{"XDG_STATE_HOME"};
    ScopedEnv home_e{"HOME", tmp.Path()};

    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/.config/pike");
    CHECK(*pike::config::DefaultDataDir() == tmp.Path() + "/.local/share/pike");
    CHECK(*pike::config::DefaultStateDir() ==
          tmp.Path() + "/.local/state/pike");
    CHECK(pike::config::UserConfigPath(*pike::config::DefaultConfigDir()) ==
          tmp.Path() + "/.config/pike/config.json");
    CHECK(pike::config::ProviderCredentialsPath(
              *pike::config::DefaultDataDir()) ==
          tmp.Path() + "/.local/share/pike/provider-credentials.json");
    CHECK(
        pike::config::ModelCatalogCachePath(*pike::config::DefaultStateDir()) ==
        tmp.Path() + "/.local/state/pike/model-catalog-cache.json");

    xc.Set(tmp.Path() + "/xc");
    xd.Set(tmp.Path() + "/xd");
    xs.Set(tmp.Path() + "/xs");
    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/xc/pike");
    CHECK(*pike::config::DefaultDataDir() == tmp.Path() + "/xd/pike");
    CHECK(*pike::config::DefaultStateDir() == tmp.Path() + "/xs/pike");

    agent_e.Set(tmp.Path() + "/agent");
    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/agent");
    CHECK(*pike::config::DefaultDataDir() == tmp.Path() + "/agent");
    CHECK(*pike::config::DefaultStateDir() == tmp.Path() + "/agent");

    cfg_e.Set("~/custom-cfg");
    CHECK(*pike::config::DefaultConfigDir() == tmp.Path() + "/custom-cfg");
    CHECK(*pike::config::ResolveConfigDir(tmp.Path() + "/explicit") ==
          tmp.Path() + "/explicit");
  }

  SUBCASE(
      "ResolveWorkspaceCandidatePath handles @, Unicode spaces, tilde, and "
      "symlinks") {
    TempDir tmp;
    const std::string home = tmp.Path() + "/home";
    const std::string ws = tmp.Path() + "/ws";
    const std::string out = tmp.Path() + "/out";
    CreateDirectories(home + "/.ssh");
    CreateDirectories(ws + "/.git/hooks");
    CreateDirectories(ws + "/spaced dir");
    CreateDirectories(out);
    ScopedEnv home_e{"HOME", home};
    const std::string ch = CanonicalPath(home);
    const std::string cw = CanonicalPath(ws);
    const std::string co = CanonicalPath(out);

    CHECK(pike::config::ResolveWorkspaceCandidatePath(
              "\xC2\xA0@~/.ssh/id_rsa\xE3\x80\x80", ws) == ch + "/.ssh/id_rsa");
    CHECK_FALSE(pike::config::IsPathWithinCanonical(ws, "@~/.ssh/id_rsa"));
    CHECK(pike::config::IsPathWithinCanonical(ws, "@.git/hooks/pre-commit"));
    CHECK(pike::config::ResolveWorkspaceCandidatePath("@spaced\xC2\xA0"
                                                      "dir/a\xE2\x80\xAF"
                                                      "b.txt",
                                                      ws) ==
          cw + "/spaced dir/a b.txt");

    REQUIRE(::symlink(out.c_str(), (ws + "/escape").c_str()) == 0);
    CHECK(pike::config::ResolveWorkspaceCandidatePath(
              "@escape/secret.txt", ws) == co + "/secret.txt");
    CHECK_FALSE(pike::config::IsPathWithinCanonical(ws, "escape/secret.txt"));

    REQUIRE(::symlink((home + "/.ssh/authorized_keys").c_str(),
                      (ws + "/dangling").c_str()) == 0);
    CHECK(pike::config::ResolveWorkspaceCandidatePath("dangling", ws) ==
          ch + "/.ssh/authorized_keys");
    CHECK_FALSE(pike::config::IsPathWithinCanonical(ws, "dangling"));
  }
}

TEST_CASE(
    "Settings loads, merges, validates, and updates user and project "
    "configuration") {
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string pdir = tmp.Path() + "/proj";
  ScopedEnv home_e{"HOME", tmp.Path()};

  SUBCASE(
      "merges trusted project overrides while keeping global-only keys and "
      "reporting diagnostics") {
    WriteFileWithParents(cdir + "/config.json", R"({
      "$schema":"https://example.invalid/s.json",
      "default_model":"anthropic/claude-sonnet-4-5","default_thinking":"medium",
      "default_project_trust":"never","steering_mode":"all",
      "http_idle_timeout_ms":"disabled",
      "providers":{"anthropic":{"protocol":"anthropic_messages","base_url":"https://api.anthropic.com","api_key_env":"ANTHROPIC_API_KEY"}},
      "compaction":{"enabled":true,"reserve_tokens":12000,"keep_recent_tokens":15000},
      "retry":{"max_retries":5,"base_delay_ms":500},
      "tui":{"theme":"dark","output_pad":2,"quiet_startup":"header","fullscreen_wheel_scroll_lines":250,"terminal":{"hyperlinks":true,"images":false,"true_color":"auto"}},
      "default_tools":["read","bash","edit","write"]
    })");
    WriteFileWithParents(pdir + "/.pike/config.json", R"({
      "default_model":"openai/gpt-5","default_project_trust":"always",
      "providers":{"openai":{"protocol":"openai_responses","base_url":"https://api.openai.com/v1"}},
      "compaction":{"reserve_tokens":8000},"tui":{"mode":"regular"},
      "default_tools":["+grep","-write"]
    })");

    const auto u = pike::config::LoadSettings(pdir, cdir, false);
    CHECK(u.diagnostics.empty());
    CHECK_FALSE(u.project_loaded);
    CHECK(u.merged.default_model ==
          std::optional<std::string>{"anthropic/claude-sonnet-4-5"});
    CHECK(u.merged.http_idle_timeout_ms == std::optional<std::uint64_t>{0});
    CHECK(u.merged.tui.fullscreen_wheel_scroll_lines == "100");
    CHECK(u.merged.tui.terminal.hyperlinks ==
          std::optional<std::string>{"true"});

    const auto t = pike::config::LoadSettings(pdir, cdir, true);
    CHECK(t.project_loaded);
    CHECK(t.merged.default_model == std::optional<std::string>{"openai/gpt-5"});
    CHECK(t.merged.compaction.reserve_tokens == 8000);
    CHECK(t.merged.compaction.keep_recent_tokens == 15000);
    CHECK(t.merged.providers.size() == 2);
    CHECK(t.merged.tui.mode == "regular");
    CHECK(t.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK(t.merged.default_project_trust ==
          pike::config::DefaultProjectTrust::kNever);
    CHECK(pike::config::ApplyToolModifiers({"read", "bash", "edit", "write"},
                                           {"+grep", "-write"}) ==
          std::vector<std::string>{"read", "bash", "edit", "grep"});

    // Unknown keys & invalid field types emit warnings; malformed JSON emits
    // kError.
    WriteFileWithParents(cdir + "/config.json", R"({
      "default_model":"gpt-5","defaultModle":"typo","compaction":{"reserve_toknes":1},
      "tui":{"editor_padding_x":"bad"},
      "providers":{"g":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","models":[{"id":"m","contextWindow":1,"pricing":{"inputPerMillion":2.0}}]}}
    })");
    const auto w = pike::config::LoadSettings(pdir, cdir, false);
    CHECK(w.merged.default_model == std::optional<std::string>{"gpt-5"});
    REQUIRE(w.diagnostics.size() == 5);
    for (const auto& diagnostic : w.diagnostics) {
      CHECK(diagnostic.severity == pike::config::DiagnosticSeverity::kWarning);
      CHECK(diagnostic.scope == "config");
      CHECK(diagnostic.path == cdir + "/config.json");
    }
    for (const std::string_view field :
         {"defaultModle", "compaction.reserve_toknes", "tui.editor_padding_x",
          "providers.g.models[0].contextWindow",
          "providers.g.models[0].pricing.inputPerMillion"}) {
      CAPTURE(field);
      CHECK(std::ranges::any_of(w.diagnostics, [field](const auto& diagnostic) {
        return diagnostic.message.find(field) != std::string::npos;
      }));
    }
    WriteFileWithParents(cdir + "/config.json", "{ broken");
    const auto bad = pike::config::LoadSettings(pdir, cdir, false);
    REQUIRE(bad.diagnostics.size() == 1);
    CHECK(bad.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(bad.diagnostics[0].scope == "config");
    CHECK(bad.diagnostics[0].path == cdir + "/config.json");
  }

  SUBCASE(
      "merges Context Compaction model overrides across scopes and warns on "
      "invalid entries") {
    WriteFileWithParents(cdir + "/config.json", R"({
      "compaction": {
        "enabled": true,
        "reserve_tokens": 16384,
        "keep_recent_tokens": 20000,
        "model_overrides": {
          "openrouter/anthropic/big-1m": {
            "reserve_tokens": 400000,
            "keep_recent_tokens": 40000
          },
          "opencode-go/deepseek-v4.1-flash": {
            "reserve_tokens": 300000
          }
        }
      }
    })");
    WriteFileWithParents(pdir + "/.pike/config.json", R"({
      "compaction": {
        "reserve_tokens": 12000,
        "model_overrides": {
          "openrouter/anthropic/big-1m": {
            "keep_recent_tokens": 50000
          }
        }
      }
    })");

    const auto merged = pike::config::LoadSettings(pdir, cdir, true);
    CHECK(merged.diagnostics.empty());
    CHECK(merged.merged.compaction.reserve_tokens == 12000);
    CHECK(merged.merged.compaction.keep_recent_tokens == 20000);
    REQUIRE(merged.merged.compaction.model_overrides.size() == 2);
    const auto& big = merged.merged.compaction.model_overrides.at(
        "openrouter/anthropic/big-1m");
    CHECK(big.reserve_tokens == std::optional<std::size_t>{400000});
    CHECK(big.keep_recent_tokens == std::optional<std::size_t>{50000});
    const auto& ds = merged.merged.compaction.model_overrides.at(
        "opencode-go/deepseek-v4.1-flash");
    CHECK(ds.reserve_tokens == std::optional<std::size_t>{300000});
    CHECK_FALSE(ds.keep_recent_tokens.has_value());

    // Invalid override entries/fields emit warnings without discarding valid
    // siblings or ordinary compaction settings.
    WriteFileWithParents(cdir + "/config.json", R"({
      "compaction": {
        "enabled": false,
        "reserve_tokens": 10000,
        "model_overrides": {
          "bad/not-object": 123,
          "bad/fields": {
            "reserve_tokens": -5,
            "keep_recent_tokens": 30000,
            "extra_typo": 1
          },
          "good/model": {
            "reserve_tokens": 200000
          }
        }
      }
    })");
    const auto diag = pike::config::LoadSettings(pdir, cdir, false);
    CHECK_FALSE(diag.merged.compaction.enabled);
    CHECK(diag.merged.compaction.reserve_tokens == 10000);
    CHECK_FALSE(
        diag.merged.compaction.model_overrides.contains("bad/not-object"));
    REQUIRE(diag.merged.compaction.model_overrides.contains("bad/fields"));
    CHECK_FALSE(diag.merged.compaction.model_overrides.at("bad/fields")
                    .reserve_tokens.has_value());
    CHECK(diag.merged.compaction.model_overrides.at("bad/fields")
              .keep_recent_tokens == std::optional<std::size_t>{30000});
    REQUIRE(diag.merged.compaction.model_overrides.contains("good/model"));
    CHECK(diag.merged.compaction.model_overrides.at("good/model")
              .reserve_tokens == std::optional<std::size_t>{200000});
    for (const std::string_view key :
         {"compaction.model_overrides.bad/not-object",
          "compaction.model_overrides.bad/fields.reserve_tokens",
          "compaction.model_overrides.bad/fields.extra_typo"}) {
      CAPTURE(key);
      CHECK(std::ranges::any_of(diag.diagnostics, [key](const auto& d) {
        return d.severity == pike::config::DiagnosticSeverity::kWarning &&
               d.message.find(key) != std::string::npos;
      }));
    }
  }

  SUBCASE(
      "updates user settings and provider routes without writing secrets while "
      "preserving unknown keys") {
    CHECK(pike::config::UpdateUserSettings("", {}).error().code ==
          pike::ErrorCode::kInvalidArgument);
    WriteFileWithParents(
        cdir + "/config.json",
        R"({"default_model":"keep/m0","custom_note":"keep","providers":{"keep":{"protocol":"anthropic_messages","base_url":"http://127.0.0.1:8080"}}})");

    pike::config::ProviderEndpointConfig gw{
        .protocol = "openai_chat_completions",
        .base_url = "http://127.0.0.1:4000/v1",
        .api_key_env = "GW_TOK",
        .prompt_cache_scope = "session",
        .models = {
            {.id = "gw-pro",
             .context_window = 200000,
             .reasoning_levels = std::vector<std::string>{"low", "xhigh"},
             .pricing =
                 pike::config::DeclaredModelPricingConfig{
                     .input_per_million = 3.0,
                     .output_per_million = 15.0,
                     .cache_write_1h_per_million = 6.0}},
            {.id = "gw-bare", .context_window = 64000},
            {.id = "gw-no-reason",
             .context_window = 64000,
             .reasoning_levels = std::vector<std::string>{}},
        }};
    pike::config::UserSettingsPatch patch;
    patch.theme = "dark";
    patch.default_thinking = "high";
    patch.auto_compaction_enabled = false;
    patch.enabled_models = std::vector<std::string>{"anthropic/*"};
    patch.providers["local_gw"] = gw;
    REQUIRE(pike::config::UpdateUserSettings(cdir, patch).has_value());

    const auto loaded = pike::config::LoadSettings(pdir, cdir, false);
    CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark"});
    CHECK_FALSE(loaded.merged.compaction.enabled);
    CHECK(loaded.merged.providers.at("local_gw") == gw);
    CHECK_FALSE(loaded.merged.providers.at("local_gw")
                    .models[1]
                    .reasoning_levels.has_value());
    CHECK(loaded.merged.providers.at("local_gw")
              .models[2]
              .reasoning_levels->empty());
    const auto document =
        pike::test::ParseJson(pike::test::ReadFile(cdir + "/config.json"));
    CHECK(document.GetString("custom_note") == "keep");
    const auto* providers = document.Find("providers");
    REQUIRE(providers != nullptr);
    CHECK(providers->Contains("keep"));
    const auto* local_gw = providers->Find("local_gw");
    REQUIRE(local_gw != nullptr);
    CHECK_FALSE(local_gw->Contains("api_key"));
    CHECK(local_gw->GetString("prompt_cache_scope") == "session");

    // Invalid prompt_cache_scope emits a warning diagnostic and resets to
    // default (std::nullopt).
    WriteFileWithParents(
        cdir + "/config.json",
        R"({"providers":{"bad_scope":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4000/v1","prompt_cache_scope":"bogus"}}})");
    const auto bad = pike::config::LoadSettings(pdir, cdir, false);
    REQUIRE(bad.merged.providers.contains("bad_scope"));
    CHECK_FALSE(
        bad.merged.providers.at("bad_scope").prompt_cache_scope.has_value());
    CHECK(std::ranges::any_of(bad.diagnostics, [](const auto& d) {
      return d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.message.find("prompt_cache_scope") != std::string::npos;
    }));

    // Restore original config before testing provider removal.
    REQUIRE(pike::config::UpdateUserSettings(cdir, patch).has_value());
    pike::config::UserSettingsPatch rm;
    rm.providers["local_gw"] = std::nullopt;
    rm.providers["bad_scope"] = std::nullopt;
    rm.clear_default_model = true;
    REQUIRE(pike::config::UpdateUserSettings(cdir, rm).has_value());
    const auto after = pike::config::LoadSettings(pdir, cdir, false);
    CHECK(after.merged.providers.empty());
    CHECK_FALSE(after.merged.default_model.has_value());
  }
}

TEST_CASE(
    "Project Trust resolves ancestor decisions, overrides, and persists "
    "cleanly") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string parent = tmp.Path() + "/repos";
  const std::string proj = parent + "/app";
  CreateDirectories(proj);

  CHECK_FALSE(pike::config::HasTrustRequiringProjectResources(proj));
  WriteFileWithParents(tmp.Path() + "/home/.agents/skills/u/SKILL.md",
                       "---\ndescription: u\n---\nb");
  CHECK_FALSE(
      pike::config::HasTrustRequiringProjectResources(tmp.Path() + "/home"));

  WriteFileWithParents(proj + "/.pike/config.json",
                       R"({"default_model":"gpt-5"})");
  CHECK(pike::config::HasTrustRequiringProjectResources(proj));
  CHECK_FALSE(pike::config::ResolveProjectTrust(
                  {.cwd = proj, .config_dir = cdir, .has_ui = false})
                  .trusted);
  CHECK(
      pike::config::ResolveProjectTrust(
          {.cwd = proj,
           .config_dir = cdir,
           .default_project_trust = pike::config::DefaultProjectTrust::kAlways})
          .trusted);
  CHECK(
      pike::config::ResolveProjectTrust(
          {.cwd = proj,
           .config_dir = cdir,
           .trust_override = true,
           .default_project_trust = pike::config::DefaultProjectTrust::kNever})
          .trusted);
  CHECK_FALSE(
      pike::config::ResolveProjectTrust(
          {.cwd = proj,
           .config_dir = cdir,
           .trust_override = false,
           .default_project_trust = pike::config::DefaultProjectTrust::kAlways})
          .trusted);

  pike::config::ProjectTrustStore store{cdir};
  REQUIRE(store.Set(parent, pike::config::TrustDecision::kTrusted).has_value());
  CHECK(
      pike::config::ResolveProjectTrust(
          {.cwd = proj,
           .config_dir = cdir,
           .default_project_trust = pike::config::DefaultProjectTrust::kNever})
          .trusted);
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUntrusted).has_value());
  CHECK_FALSE(
      pike::config::ResolveProjectTrust(
          {.cwd = proj,
           .config_dir = cdir,
           .default_project_trust = pike::config::DefaultProjectTrust::kAlways})
          .trusted);
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUndecided).has_value());
  CHECK(pike::config::ResolveProjectTrust({.cwd = proj, .config_dir = cdir})
            .trusted);

  CheckDirectoryHasPersistedFileWithoutTempArtifacts(cdir, store.path());
}

TEST_CASE(
    "Context File discovery selects nearest overrides and tracks system prompt "
    "changes") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string repo = tmp.Path() + "/repo";
  const std::string sub = repo + "/pkg";
  CreateDirectories(repo + "/.git");

  WriteFileWithParents(cdir + "/AGENTS.md", "global");
  WriteFileWithParents(repo + "/CLAUDE.md", "claude");
  WriteFileWithParents(repo + "/AGENTS.md", "root");
  WriteFileWithParents(sub + "/AGENTS.md", "sub");
  WriteFileWithParents(sub + "/AGENTS.override.md", "sub-override");
  const auto files = pike::config::DiscoverContextFiles(sub, cdir);
  REQUIRE(files.size() == 3);
  CHECK(files[0].content == "global");
  CHECK(files[1].content == "root");
  CHECK(files[2].content == "sub-override");

  const auto d = pike::config::DiffSystemPromptSections(
      pike::config::BuildSystemPromptSections(
          {.append_system_prompt = "v1", .cwd = sub, .context_files = files}),
      pike::config::BuildSystemPromptSections(
          {.append_system_prompt = "v2", .cwd = sub, .context_files = files}));
  REQUIRE(d.size() == 1);
  CHECK(d[0].name == "addendum");
}

TEST_CASE("Skill loading obeys Project Trust and expands slash commands") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string repo = tmp.Path() + "/repo";
  const std::string sub = repo + "/pkg";
  CreateDirectories(repo + "/.git");

  WriteFileWithParents(cdir + "/skills/u/SKILL.md",
                       "---\nname: u\ndescription: U\n---\nUB");
  WriteFileWithParents(cdir + "/skills/hidden-skill/SKILL.md",
                       "---\nname: hidden-skill\ndescription: "
                       "H\ndisable-model-invocation: true\n---\nHB");
  WriteFileWithParents(sub + "/.pike/skills/p/SKILL.md",
                       "---\nname: p\ndescription: P\n---\nPB");
  WriteFileWithParents(repo + "/.agents/skills/a/SKILL.md",
                       "---\nname: a\ndescription: A\n---\nAB");
  const auto u_skills = pike::config::LoadSkills({.cwd = sub,
                                                  .config_dir = cdir,
                                                  .project_trusted = false,
                                                  .include_defaults = true});
  CHECK(u_skills.skills.size() == 2);
  CHECK(pike::config::FormatSkillsForPrompt(u_skills.skills)
            .find("hidden-skill") == std::string::npos);

  const auto t_skills = pike::config::LoadSkills({.cwd = sub,
                                                  .config_dir = cdir,
                                                  .project_trusted = true,
                                                  .include_defaults = true});
  CHECK(t_skills.skills.size() == 4);
  CHECK(pike::config::ExpandSkillCommand("/skill:p run", t_skills.skills)
            .find("PB") != std::string::npos);
}

TEST_CASE(
    "Prompt Template discovery obeys Project Trust and expands positional "
    "arguments") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string repo = tmp.Path() + "/repo";
  const std::string sub = repo + "/pkg";

  WriteFileWithParents(
      cdir + "/prompts/rev.md",
      "---\ndescription: R\n---\nReview $1 ${2:-ok} $ARGUMENTS ${@:2}");
  WriteFileWithParents(sub + "/.pike/prompts/dep.md", "Deploy $1");
  const auto tmpls =
      pike::config::LoadPromptTemplates({.cwd = sub,
                                         .config_dir = cdir,
                                         .project_trusted = true,
                                         .include_defaults = true});
  REQUIRE(tmpls.templates.size() == 2);
  CHECK(pike::config::ExpandPromptTemplate(
            R"(/rev "$2" sec)", tmpls.templates) == "Review $2 sec $2 sec sec");
}

TEST_CASE(
    "ResourceLoader reloads project settings and Skill directories after "
    "Project Trust changes") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string repo = tmp.Path() + "/repo";
  const std::string sub = repo + "/pkg";

  WriteFileWithParents(cdir + "/extra-skills/ue/SKILL.md",
                       "---\ndescription: UE\n---\nb");
  WriteFileWithParents(sub + "/.pike/extra-skills/pe/SKILL.md",
                       "---\ndescription: PE\n---\nb");
  WriteFileWithParents(cdir + "/config.json",
                       R"({"skill_dirs":["extra-skills"]})");
  WriteFileWithParents(
      sub + "/.pike/config.json",
      R"({"default_model":"proj-m","skill_dirs":["extra-skills"]})");

  pike::config::ResourceLoader loader({.cwd = sub, .config_dir = cdir});
  auto s1 = loader.Reload();
  REQUIRE(s1.has_value());
  CHECK_FALSE(s1->trust.trusted);
  CHECK_FALSE(s1->settings.merged.default_model.has_value());

  REQUIRE(pike::config::ProjectTrustStore{cdir}
              .Set(sub, pike::config::TrustDecision::kTrusted)
              .has_value());
  auto s2 = loader.Reload();
  REQUIRE(s2.has_value());
  CHECK(s2->trust.trusted);
  CHECK(s2->settings.merged.default_model ==
        std::optional<std::string>{"proj-m"});
  bool saw_ue = false, saw_pe = false;
  for (const auto& sk : s2->skills) {
    saw_ue = saw_ue || sk.name == "ue";
    saw_pe = saw_pe || sk.name == "pe";
  }
  CHECK(saw_ue);
  CHECK(saw_pe);
}

TEST_CASE("Settings persist the snake_case configuration contract") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());

  pike::config::UserSettingsPatch patch{};
  patch.default_provider = "anthropic";
  patch.default_model = "anthropic/claude-sonnet-4-5";
  patch.theme = "dark";
  patch.default_thinking = "medium";
  patch.http_idle_timeout_ms = 60000;
  patch.show_cache_miss_notices = true;
  patch.quiet_startup = "header";
  patch.default_project_trust = pike::config::DefaultProjectTrust::kAsk;
  patch.double_escape_action = "tree";
  patch.tree_filter_mode = "default";
  patch.enable_skill_commands = true;
  patch.tui_mode = "fullscreen";
  patch.fullscreen_exit_output = "transcript";
  patch.fullscreen_scrollbar = "auto";
  patch.fullscreen_copy_on_select = true;
  patch.fullscreen_wheel_scroll_lines = "3";
  patch.hide_thinking_block = false;
  patch.steering_mode = pike::config::QueueDeliveryMode::kOneAtATime;
  patch.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
  patch.auto_compaction_enabled = true;
  patch.auto_retry_enabled = true;
  patch.show_images = true;
  patch.image_width_cells = 60;
  patch.auto_resize_images = true;
  patch.block_images = false;
  patch.editor_padding_x = 1;
  patch.output_pad = 1;
  patch.autocomplete_max_visible = 5;
  patch.show_hardware_cursor = false;
  patch.clear_on_shrink = false;
  patch.show_terminal_progress = true;
  patch.markdown_mermaid = "streaming";
  patch.enabled_models =
      std::vector<std::string>{"anthropic/claude-sonnet-4-5"};
  patch.providers["local_gateway"] = pike::config::ProviderEndpointConfig{
      .protocol = "openai_chat_completions",
      .base_url = "http://127.0.0.1:4000/v1",
      .api_key_env = "LOCAL_GATEWAY_KEY",
      .extra_headers = {{"x_custom_header", "value"}},
      .models =
          {
              pike::config::DeclaredModelConfig{
                  .id = "gw-pro",
                  .name = "Gateway Pro",
                  .context_window = 200000,
                  .max_output_tokens = 16384,
                  .input_modalities = {"text", "image"},
                  .reasoning_levels =
                      std::vector<std::string>{"low", "high", "xhigh"},
                  .pricing =
                      pike::config::DeclaredModelPricingConfig{
                          .input_per_million = 3.0,
                          .output_per_million = 15.0,
                          .cache_read_per_million = 0.3,
                          .cache_write_per_million = 3.75,
                          .cache_write_1h_per_million = 6.0,
                      },
              },
          },
  };

  const auto status = pike::config::UpdateUserSettings(tmp.Path(), patch);
  REQUIRE(status.has_value());

  const auto saved = pike::test::ReadFile(tmp.Path() + "/config.json");
  pike::test::CheckPersistedJson(saved, R"({
    "default_model": "anthropic/claude-sonnet-4-5",
    "default_thinking": "medium",
    "http_idle_timeout_ms": 60000,
    "default_project_trust": "ask",
    "steering_mode": "one_at_a_time",
    "follow_up_mode": "all",
    "compaction": {"enabled": true},
    "retry": {"enabled": true},
    "enabled_models": ["anthropic/claude-sonnet-4-5"],
    "tui": {
      "default_provider": "anthropic",
      "theme": "dark",
      "show_cache_miss_notices": true,
      "quiet_startup": "header",
      "double_escape_action": "tree",
      "tree_filter_mode": "default",
      "enable_skill_commands": true,
      "mode": "fullscreen",
      "fullscreen_exit_output": "transcript",
      "fullscreen_scrollbar": "auto",
      "fullscreen_copy_on_select": true,
      "fullscreen_wheel_scroll_lines": 3,
      "hide_thinking_block": false,
      "editor_padding_x": 1,
      "output_pad": 1,
      "autocomplete_max_visible": 5,
      "show_hardware_cursor": false,
      "terminal": {
        "show_images": true,
        "image_width_cells": 60,
        "clear_on_shrink": false,
        "show_terminal_progress": true
      },
      "images": {"auto_resize": true, "block_images": false},
      "markdown": {"mermaid": "streaming"}
    },
    "providers": {
      "local_gateway": {
        "protocol": "openai_chat_completions",
        "base_url": "http://127.0.0.1:4000/v1",
        "api_key_env": "LOCAL_GATEWAY_KEY",
        "extra_headers": {"x_custom_header": "value"},
        "models": [{
          "id": "gw-pro",
          "name": "Gateway Pro",
          "context_window": 200000,
          "max_output_tokens": 16384,
          "input_modalities": ["text", "image"],
          "reasoning_levels": ["low", "high", "xhigh"],
          "pricing": {
            "input_per_million": 3.0,
            "output_per_million": 15.0,
            "cache_read_per_million": 0.3,
            "cache_write_per_million": 3.75,
            "cache_write_1h_per_million": 6.0
          }
        }]
      }
    }
  })");
  pike::test::AssertJsonSnakeCase("config.json", saved);
}

TEST_CASE(
    "Settings preserves escaped ASCII control characters alongside invalid "
    "sibling fields") {
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string pdir = tmp.Path() + "/proj";

  // Valid config containing \u001b and \u0007 escapes alongside one mistyped
  // sibling key exercises both full-object and per-field re-serialization in
  // LoadSettings without corrupting control-character strings.
  WriteFileWithParents(cdir + "/config.json", R"({
    "default_model": "custom/model-\u001b[31mred\u0007",
    "tui": {"theme": "dark\u001b[0m", "editor_padding_x": "bad"}
  })");

  const auto loaded = pike::config::LoadSettings(pdir, cdir, false);
  CHECK(loaded.merged.default_model ==
        std::optional<std::string>{"custom/model-\x1b[31mred\x07"});
  CHECK(loaded.merged.tui.theme == std::optional<std::string>{"dark\x1b[0m"});
  REQUIRE(loaded.diagnostics.size() == 1);
  CHECK(loaded.diagnostics[0].message.find("tui.editor_padding_x") !=
        std::string::npos);
}

TEST_CASE(
    "Settings edge cases: exact warning formats, deep merges, sanitization, "
    "and user-patch preservation") {
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string pdir = tmp.Path() + "/proj";
  ScopedEnv home_e{"HOME", tmp.Path()};

  SUBCASE(
      "formats unknown-key warnings, ignores $schema, and rejects non-object "
      "roots") {
    WriteFileWithParents(cdir + "/config.json", R"({
      "$schema": "https://example.invalid/schema.json",
      "unknown_user_key": 1,
      "tui": {"unknown_tui_key": true}
    })");
    WriteFileWithParents(pdir + "/.pike/config.json", R"({
      "unknown_proj_key": 2
    })");

    const auto res = pike::config::LoadSettings(pdir, cdir, true);
    REQUIRE(res.diagnostics.size() == 3);
    CHECK(std::ranges::any_of(res.diagnostics, [&](const auto& d) {
      return d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.scope == "config" && d.path == cdir + "/config.json" &&
             d.message ==
                 "unknown user config.json key 'unknown_user_key' (ignored)";
    }));
    CHECK(std::ranges::any_of(res.diagnostics, [&](const auto& d) {
      return d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.scope == "config" && d.path == cdir + "/config.json" &&
             d.message ==
                 "unknown user config.json key 'tui.unknown_tui_key' (ignored)";
    }));
    CHECK(std::ranges::any_of(res.diagnostics, [&](const auto& d) {
      return d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.scope == "config" && d.path == pdir + "/.pike/config.json" &&
             d.message ==
                 "unknown project config.json key 'unknown_proj_key' (ignored)";
    }));

    WriteFileWithParents(cdir + "/config.json", "[1, 2, 3]");
    const auto non_obj = pike::config::LoadSettings(pdir, cdir, false);
    REQUIRE(non_obj.diagnostics.size() == 1);
    CHECK(non_obj.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(non_obj.diagnostics[0].message ==
          "invalid user config.json: expected a JSON object");
  }

  SUBCASE(
      "deep-merges providers, extra_headers, model_thinking_levels, "
      "default_tools modifiers, and TUI sub-objects") {
    WriteFileWithParents(cdir + "/config.json", R"({
      "default_tools": ["read", "edit", "write"],
      "http_proxy": "",
      "providers": {
        "gw": {
          "protocol": "",
          "base_url": "http://127.0.0.1:4000/v1",
          "api_key_env": "GW_KEY",
          "extra_headers": {"X-User": "1", "X-Shared": "user"},
          "prompt_cache_scope": "SESSION",
          "models": [{
            "id": "m1",
            "context_window": -100,
            "max_output_tokens": -5,
            "pricing": {
              "input_per_million": -2.0,
              "output_per_million": 5.0,
              "cache_write_1h_per_million": -1.0
            }
          }]
        }
      },
      "tui": {
        "model_thinking_levels": {"a/m1": "high", "shared/m": "low"},
        "quiet_startup": true,
        "fullscreen_wheel_scroll_lines": "auto",
        "branch_summary": {"reserve_tokens": 10000, "skip_prompt": true},
        "terminal": {"show_images": false, "image_width_cells": 80, "images": "kitty"},
        "images": {"auto_resize": false, "block_images": true},
        "markdown": {"code_block_indent": "    ", "mermaid": "final"}
      }
    })");
    WriteFileWithParents(pdir + "/.pike/config.json", R"({
      "default_tools": ["+grep", "-write"],
      "providers": {
        "gw": {
          "extra_headers": {"X-Project": "2", "X-Shared": "proj"}
        }
      },
      "tui": {
        "model_thinking_levels": {"b/m2": "medium", "shared/m": "xhigh"},
        "branch_summary": {"reserve_tokens": 20000},
        "terminal": {"image_width_cells": 50},
        "markdown": {"mermaid": "off"}
      }
    })");

    const auto loaded = pike::config::LoadSettings(pdir, cdir, true);
    CHECK(loaded.diagnostics.empty());
    CHECK_FALSE(loaded.merged.http_proxy.has_value());
    CHECK(loaded.merged.default_tools ==
          std::optional<std::vector<std::string>>{
              {"read", "edit", "write", "+grep", "-write"}});
    REQUIRE(loaded.merged.providers.contains("gw"));
    const auto& gw = loaded.merged.providers.at("gw");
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

    CHECK(loaded.merged.tui.model_thinking_levels ==
          std::map<std::string, std::string>{
              {"a/m1", "high"}, {"b/m2", "medium"}, {"shared/m", "xhigh"}});
    CHECK(loaded.merged.tui.quiet_startup == "true");
    CHECK(loaded.merged.tui.fullscreen_wheel_scroll_lines == "auto");
    CHECK(loaded.merged.tui.branch_summary.reserve_tokens == 20000);
    CHECK(loaded.merged.tui.branch_summary.skip_prompt);
    CHECK_FALSE(loaded.merged.tui.terminal.show_images);
    CHECK(loaded.merged.tui.terminal.image_width_cells == 50);
    CHECK(loaded.merged.tui.terminal.images ==
          std::optional<std::string>{"kitty"});
    CHECK_FALSE(loaded.merged.tui.images.auto_resize);
    CHECK(loaded.merged.tui.images.block_images);
    CHECK(loaded.merged.tui.markdown.code_block_indent == "    ");
    CHECK(loaded.merged.tui.markdown.mermaid == "off");

    // Non-modifier project default_tools replaces user default_tools.
    WriteFileWithParents(pdir + "/.pike/config.json",
                         R"({"default_tools": ["read", "bash"]})");
    const auto replaced = pike::config::LoadSettings(pdir, cdir, true);
    CHECK(replaced.merged.default_tools ==
          std::optional<std::vector<std::string>>{{"read", "bash"}});
  }

  SUBCASE(
      "UpdateUserSettings preserves nested unknown keys, encodes special "
      "values, and fails on malformed JSON") {
    WriteFileWithParents(cdir + "/config.json", R"({
      "top_extra": 42,
      "tui": {"nested_extra": "keep-me", "model_thinking_levels": {"a/1": "low"}}
    })");

    pike::config::UserSettingsPatch p1;
    p1.http_idle_timeout_ms = 0;
    p1.quiet_startup = "true";
    p1.fullscreen_wheel_scroll_lines = "auto";
    p1.model_thinking_levels["b/2"] = "high";
    p1.model_thinking_levels["a/1"] = std::nullopt;
    p1.enabled_models = std::vector<std::string>{"openai/*"};
    REQUIRE(pike::config::UpdateUserSettings(cdir, p1).has_value());

    auto doc =
        pike::test::ParseJson(pike::test::ReadFile(cdir + "/config.json"));
    CHECK(doc.GetInt64("top_extra") == 42);
    CHECK(doc.GetString("http_idle_timeout_ms") == "disabled");
    const auto* tui = doc.Find("tui");
    REQUIRE(tui != nullptr);
    CHECK(tui->GetString("nested_extra") == "keep-me");
    CHECK(tui->GetBool("quiet_startup") == true);
    CHECK(tui->GetString("fullscreen_wheel_scroll_lines") == "auto");
    const auto* mtl = tui->Find("model_thinking_levels");
    REQUIRE(mtl != nullptr);
    CHECK_FALSE(mtl->Contains("a/1"));
    CHECK(mtl->GetString("b/2") == "high");

    // Erasing last model_thinking_levels entry removes the sub-object;
    // clear_enabled_models erases enabled_models; quiet_startup="false" writes
    // boolean false.
    pike::config::UserSettingsPatch p2;
    p2.model_thinking_levels["b/2"] = std::nullopt;
    p2.clear_enabled_models = true;
    p2.quiet_startup = "false";
    REQUIRE(pike::config::UpdateUserSettings(cdir, p2).has_value());

    doc = pike::test::ParseJson(pike::test::ReadFile(cdir + "/config.json"));
    CHECK_FALSE(doc.Contains("enabled_models"));
    tui = doc.Find("tui");
    REQUIRE(tui != nullptr);
    CHECK_FALSE(tui->Contains("model_thinking_levels"));
    CHECK(tui->GetBool("quiet_startup") == false);

    // Malformed existing config.json fails with kParseError.
    WriteFileWithParents(cdir + "/config.json", "{ broken");
    const auto err = pike::config::UpdateUserSettings(cdir, p2);
    REQUIRE_FALSE(err.has_value());
    CHECK(err.error().code == pike::ErrorCode::kParseError);
  }
}

TEST_CASE(
    "Named resource discovery enforces precedence, collision diagnostics, and "
    "missing/invalid path diagnostics across Skills, Prompts, and Themes") {
  TempDir tmp;
  ScopedEnv home_e{"HOME", tmp.Path() + "/home"};
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string proj = tmp.Path() + "/proj";
  CreateDirectories(proj);

  SUBCASE(
      "Skills precedence, collision diagnostics, symlink dedup, and missing "
      "paths") {
    WriteFileWithParents(proj + "/.pike/skills/shared/SKILL.md",
                         "---\nname: shared\ndescription: project\n---\nP");
    WriteFileWithParents(cdir + "/skills/shared/SKILL.md",
                         "---\nname: shared\ndescription: user\n---\nU");
    WriteFileWithParents(tmp.Path() + "/extra/explicit-only/SKILL.md",
                         "---\nname: explicit-only\ndescription: E\n---\nE");
    WriteFileWithParents(tmp.Path() + "/not-md.txt", "hello");
    // Symlink to the exact same physical user skill file should dedup silently.
    CreateDirectories(tmp.Path() + "/sym-skills");
    REQUIRE(::symlink((proj + "/.pike/skills/shared/SKILL.md").c_str(),
                      (tmp.Path() + "/sym-skills/dup.md").c_str()) == 0);

    const auto res = pike::config::LoadSkills({
        .cwd = proj,
        .config_dir = cdir,
        .project_trusted = true,
        .include_defaults = true,
        .settings_skill_paths = {tmp.Path() + "/missing-settings",
                                 tmp.Path() + "/not-md.txt",
                                 tmp.Path() + "/sym-skills"},
        .explicit_skill_paths = {tmp.Path() + "/missing-explicit",
                                 tmp.Path() + "/extra"},
    });

    REQUIRE(res.skills.size() == 2);
    CHECK(res.skills[0].name == "shared");
    CHECK(res.skills[0].description == "project");
    CHECK(res.skills[0].scope == pike::config::ResourceScope::kProject);
    CHECK(res.skills[1].name == "explicit-only");

    // Expect: missing settings (kWarning), not-md (kWarning), missing explicit
    // (kError), collision (kCollision, emitted last). No duplicate collision
    // from symlink!
    REQUIRE(res.diagnostics.size() == 4);
    CHECK(res.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(res.diagnostics[0].message == "Skill path does not exist");
    CHECK(res.diagnostics[1].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(res.diagnostics[1].message == "skill path is not a markdown file");
    CHECK(res.diagnostics[2].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(res.diagnostics[2].message == "Skill path does not exist");
    CHECK(res.diagnostics[3].severity ==
          pike::config::DiagnosticSeverity::kCollision);
    CHECK(res.diagnostics[3].scope == "skill");
    CHECK(res.diagnostics[3].message == "name \"shared\" collision");
    REQUIRE(res.diagnostics[3].collision.has_value());
    CHECK(res.diagnostics[3].collision->resource_type == "skill");
    CHECK(res.diagnostics[3].collision->winner_path ==
          proj + "/.pike/skills/shared/SKILL.md");
    CHECK(res.diagnostics[3].collision->loser_path ==
          cdir + "/skills/shared/SKILL.md");

    // include_defaults=false skips defaults and settings paths but still loads
    // explicit paths.
    const auto exp_only = pike::config::LoadSkills({
        .cwd = proj,
        .config_dir = cdir,
        .project_trusted = true,
        .include_defaults = false,
        .settings_skill_paths = {tmp.Path() + "/missing-settings"},
        .explicit_skill_paths = {tmp.Path() + "/extra"},
    });
    REQUIRE(exp_only.skills.size() == 1);
    CHECK(exp_only.skills[0].name == "explicit-only");
    CHECK(exp_only.diagnostics.empty());
  }

  SUBCASE(
      "Prompt Templates precedence, collision format, and path diagnostics") {
    WriteFileWithParents(proj + "/.pike/prompts/deploy.md", "Project deploy");
    WriteFileWithParents(cdir + "/prompts/deploy.md", "User deploy");
    WriteFileWithParents(tmp.Path() + "/not-md.txt", "hello");

    const auto res = pike::config::LoadPromptTemplates({
        .cwd = proj,
        .config_dir = cdir,
        .project_trusted = true,
        .include_defaults = true,
        .settings_prompt_paths = {tmp.Path() + "/missing-settings",
                                  tmp.Path() + "/not-md.txt"},
        .explicit_prompt_paths = {tmp.Path() + "/missing-explicit"},
    });

    REQUIRE(res.templates.size() == 1);
    CHECK(res.templates[0].name == "deploy");
    CHECK(res.templates[0].content == "Project deploy");
    REQUIRE(res.diagnostics.size() == 4);
    CHECK(res.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(res.diagnostics[0].message == "Prompt template path does not exist");
    CHECK(res.diagnostics[1].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(res.diagnostics[1].message ==
          "prompt template path is not a markdown file");
    CHECK(res.diagnostics[2].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(res.diagnostics[2].message == "Prompt template path does not exist");
    CHECK(res.diagnostics[3].severity ==
          pike::config::DiagnosticSeverity::kCollision);
    CHECK(res.diagnostics[3].scope == "prompt");
    CHECK(res.diagnostics[3].message == "name \"/deploy\" collision");
    REQUIRE(res.diagnostics[3].collision.has_value());
    CHECK(res.diagnostics[3].collision->resource_type == "prompt");
    CHECK(res.diagnostics[3].collision->winner_path ==
          proj + "/.pike/prompts/deploy.md");
    CHECK(res.diagnostics[3].collision->loser_path ==
          cdir + "/prompts/deploy.md");
  }

  SUBCASE(
      "Themes precedence, filename stem fallback, malformed JSON, and path "
      "diagnostics") {
    WriteFileWithParents(proj + "/.pike/themes/solar.json",
                         R"({"name": "solar", "colors": {}})");
    WriteFileWithParents(cdir + "/themes/custom.json",
                         R"({"name": "solar", "colors": {}})");
    WriteFileWithParents(cdir + "/themes/stem-only.json", R"({"colors": {}})");
    WriteFileWithParents(cdir + "/themes/broken.json", "{ bad");
    WriteFileWithParents(tmp.Path() + "/not-json.txt", "hello");

    pike::config::ResourceLoader loader({
        .cwd = proj,
        .config_dir = cdir,
        .project_trust_override = true,
        .additional_theme_paths = {tmp.Path() + "/missing-theme",
                                   tmp.Path() + "/not-json.txt"},
    });
    const auto snap = loader.Reload();
    REQUIRE(snap.has_value());
    REQUIRE(snap->themes.size() == 2);
    CHECK(snap->themes[0].name == "solar");
    CHECK(snap->themes[0].file_path == proj + "/.pike/themes/solar.json");
    CHECK(snap->themes[1].name == "stem-only");

    CHECK(std::ranges::any_of(snap->diagnostics, [](const auto& d) {
      return d.scope == "theme" &&
             d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.message == "invalid theme JSON";
    }));
    CHECK(std::ranges::any_of(snap->diagnostics, [](const auto& d) {
      return d.scope == "theme" &&
             d.severity == pike::config::DiagnosticSeverity::kError &&
             d.message == "Theme path does not exist";
    }));
    CHECK(std::ranges::any_of(snap->diagnostics, [](const auto& d) {
      return d.scope == "theme" &&
             d.severity == pike::config::DiagnosticSeverity::kWarning &&
             d.message == "theme path is not a json file";
    }));
    CHECK(std::ranges::any_of(snap->diagnostics, [&](const auto& d) {
      return d.scope == "theme" &&
             d.severity == pike::config::DiagnosticSeverity::kCollision &&
             d.message == "name \"solar\" collision" &&
             d.collision.has_value() &&
             d.collision->winner_path == proj + "/.pike/themes/solar.json" &&
             d.collision->loser_path == cdir + "/themes/custom.json";
    }));
  }
}

TEST_CASE(
    "Project Trust store handles advisory lock contention, null entries, and "
    "malformed JSON") {
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string proj = tmp.Path() + "/proj";
  CreateDirectories(proj);
  const pike::config::ProjectTrustStore store{cdir};

  // Null JSON entry counts as undecided.
  const std::string canon_proj = CanonicalPath(proj);
  WriteFileWithParents(store.path(),
                       std::string{"{\""} + canon_proj + "\": null}\n");
  const auto undecided = store.Get(proj);
  REQUIRE(undecided.has_value());
  CHECK(*undecided == pike::config::TrustDecision::kUndecided);

  // Invalid JSON value type produces kParseError.
  WriteFileWithParents(store.path(),
                       std::string{"{\""} + canon_proj + "\": \"yes\"}\n");
  const auto bad_type = store.Get(proj);
  REQUIRE_FALSE(bad_type.has_value());
  CHECK(bad_type.error().code == pike::ErrorCode::kParseError);

  // Restore valid store and verify exclusive advisory lock blocks reads/writes.
  WriteFileWithParents(store.path(),
                       std::string{"{\""} + canon_proj + "\": true}\n");
  {
    auto lock = pike::AdvisoryFileLock::Acquire(
        store.path() + ".lock", {.exclusive = true, .label = "test lock"});
    REQUIRE(lock.has_value());
    const auto contended_get = store.Get(proj);
    REQUIRE_FALSE(contended_get.has_value());
    CHECK(contended_get.error().code == pike::ErrorCode::kIoError);

    const auto contended_set =
        store.Set(proj, pike::config::TrustDecision::kUntrusted);
    REQUIRE_FALSE(contended_set.has_value());
    CHECK(contended_set.error().code == pike::ErrorCode::kIoError);
  }
  const auto after_unlock = store.Get(proj);
  REQUIRE(after_unlock.has_value());
  CHECK(*after_unlock == pike::config::TrustDecision::kTrusted);
}
