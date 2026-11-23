#include <doctest/doctest.h>

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-config-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      fs::remove_all(fs::path{path_}, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name,
                     std::optional<std::string> value = std::nullopt)
      : name_(std::move(name)) {
    if (const char* existing = std::getenv(name_.c_str());
        existing != nullptr) {
      previous_ = std::string{existing};
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& value) {
    ::setenv(name_.c_str(), value.c_str(), 1);
  }
  void Unset() { ::unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> previous_{};
};

void WriteFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  fs::create_directories(fs::path{path}.parent_path(), ec);
  REQUIRE(!ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), f) == content.size());
  REQUIRE(std::fclose(f) == 0);
}

}  // namespace

TEST_CASE(
    "Config AgentPaths: resolves PIKE_AGENT_DIR, ~, and HOME/.pike/agent") {
  TempDir tmp;
  ScopedEnv agent_env{"PIKE_AGENT_DIR"};
  ScopedEnv home_env{"HOME", tmp.Path()};

  SUBCASE("defaults to $HOME/.pike/agent") {
    auto dir = pike::config::DefaultAgentDir();
    REQUIRE(dir.has_value());
    CHECK(*dir == tmp.Path() + "/.pike/agent");
  }

  SUBCASE("PIKE_AGENT_DIR overrides HOME and expands tilde") {
    agent_env.Set("~/custom-agent");
    auto dir = pike::config::DefaultAgentDir();
    REQUIRE(dir.has_value());
    CHECK(*dir == tmp.Path() + "/custom-agent");
  }

  SUBCASE("explicit override wins over PIKE_AGENT_DIR") {
    agent_env.Set(tmp.Path() + "/env-agent");
    auto dir = pike::config::ResolveAgentDir(tmp.Path() + "/explicit-agent");
    REQUIRE(dir.has_value());
    CHECK(*dir == tmp.Path() + "/explicit-agent");
  }
}

TEST_CASE(
    "Config Settings: merges user and trusted project camelCase settings.json "
    "with pi parity key triage and global-only enforcement") {
  TempDir tmp;
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string project_dir = tmp.Path() + "/project";

  WriteFile(agent_dir + "/settings.json", R"({
    "$schema": "https://pi.dev/schemas/settings.schema.json",
    "defaultModel": "claude-sonnet",
    "defaultThinkingLevel": "medium",
    "defaultProjectTrust": "never",
    "cacheWarming": "off",
    "sessionDir": "~/my-sessions",
    "steeringMode": "all",
    "compaction": {
      "enabled": true,
      "reserveTokens": 12000,
      "keepRecentTokens": 15000
    },
    "retry": {
      "maxRetries": 5,
      "baseDelayMs": 500
    },
    "defaultTools": ["read", "bash", "edit", "write"],
    "extensions": ["./my-ext.ts"],
    "packages": ["npm:demo"],
    "enableAnalytics": true
  })");

  WriteFile(project_dir + "/.pike/settings.json", R"({
    "defaultModel": "gpt-5",
    "defaultProjectTrust": "always",
    "cacheWarming": "idle",
    "sessionDir": "/tmp/project-sessions",
    "compaction": {
      "reserveTokens": 8000
    },
    "defaultTools": ["+codemode", "-write"],
    "warnings": {"anthropicExtraUsage": false}
  })");

  ScopedEnv home_env{"HOME", tmp.Path()};

  SUBCASE("untrusted workspace ignores .pike/settings.json") {
    const auto loaded = pike::config::LoadSettings(project_dir, agent_dir,
                                                   /*project_trusted=*/false);
    CHECK(loaded.diagnostics.empty());
    CHECK_FALSE(loaded.project_loaded);
    CHECK(loaded.merged.default_model ==
          std::optional<std::string>{"claude-sonnet"});
    CHECK(loaded.merged.compaction.reserve_tokens == 12000);
    CHECK(loaded.merged.compaction.keep_recent_tokens == 15000);
    CHECK(loaded.merged.retry.max_retries == 5);
    CHECK(loaded.merged.retry.base_delay_ms == 500);
    CHECK(loaded.merged.steering_mode == pike::config::QueueDeliveryMode::kAll);
    CHECK(loaded.merged.default_project_trust ==
          pike::config::DefaultProjectTrust::kNever);
    CHECK(loaded.merged.session_dir ==
          std::optional<std::string>{tmp.Path() + "/my-sessions"});
  }

  SUBCASE(
      "trusted workspace deep-merges project settings while preserving "
      "global-only keys") {
    const auto loaded = pike::config::LoadSettings(project_dir, agent_dir,
                                                   /*project_trusted=*/true);
    CHECK(loaded.diagnostics.empty());
    CHECK(loaded.project_loaded);
    CHECK(loaded.merged.default_model == std::optional<std::string>{"gpt-5"});
    // Deep merge preserves untouched sibling fields.
    CHECK(loaded.merged.compaction.reserve_tokens == 8000);
    CHECK(loaded.merged.compaction.keep_recent_tokens == 15000);
    // Global-only keys are never overridden by project settings.
    CHECK(loaded.merged.default_project_trust ==
          pike::config::DefaultProjectTrust::kNever);
    CHECK(loaded.merged.cache_warming == "off");
    // defaultTools modifiers append to inherited list and resolve cleanly.
    REQUIRE(loaded.merged.default_tools.has_value());
    const auto resolved_tools =
        pike::config::ResolveDefaultTools(*loaded.merged.default_tools);
    CHECK(resolved_tools ==
          std::vector<std::string>{"read", "bash", "edit", "codemode"});
  }

  SUBCASE("pre-trust sessionDir resolves before trust gating") {
    const auto session_dir =
        pike::config::ReadPreTrustSessionDir(project_dir, agent_dir);
    CHECK(session_dir == std::optional<std::string>{"/tmp/project-sessions"});
  }

  SUBCASE(
      "three-state key triage warns on typos, silently ignores excluded pi "
      "keys, and rejects legacy migration aliases") {
    WriteFile(agent_dir + "/settings.json", R"({
      "defaultModel": "claude-sonnet",
      "queueMode": "all",
      "websockets": true,
      "defaultModle": "typo-value",
      "unknownFutureKey": {"nested": [1, 2, 3]},
      "retry": {
        "maxDelayMs": 5000,
        "provider": {"badProviderField": 1}
      },
      "compaction": {
        "reserveToknes": 1000
      }
    })");
    const auto loaded =
        pike::config::LoadSettings(project_dir, agent_dir, false);
    CHECK(loaded.merged.default_model ==
          std::optional<std::string>{"claude-sonnet"});
    // Deprecated pi aliases (queueMode, websockets, retry.maxDelayMs) are
    // excluded with zero migration debt — defaults remain untouched and no
    // warning is emitted.
    CHECK(loaded.merged.steering_mode ==
          pike::config::QueueDeliveryMode::kOneAtATime);
    CHECK(loaded.merged.transport == "auto");
    CHECK(loaded.merged.retry.provider.max_retry_delay_ms == 60000);
    // Truly unknown top-level and nested keys emit high-SNR warnings without
    // aborting load.
    REQUIRE(loaded.diagnostics.size() == 4);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[0].scope == "settings");
    CHECK(loaded.diagnostics[0].message.find("defaultModle") !=
          std::string::npos);
    CHECK(loaded.diagnostics[1].message.find("unknownFutureKey") !=
          std::string::npos);
    CHECK(loaded.diagnostics[2].message.find("compaction.reserveToknes") !=
          std::string::npos);
    CHECK(loaded.diagnostics[3].message.find(
              "retry.provider.badProviderField") != std::string::npos);
  }

  SUBCASE(
      "polymorphic union fields decode cleanly and invalid field types "
      "isolate with warnings") {
    WriteFile(agent_dir + "/settings.json", R"({
      "defaultModel": "gpt-5",
      "quietStartup": "header",
      "httpIdleTimeoutMs": "disabled",
      "fullscreenWheelScrollLines": 250,
      "terminal": {
        "hyperlinks": true,
        "images": false,
        "trueColor": "auto"
      },
      "editorPaddingX": "not-a-number"
    })");
    const auto loaded =
        pike::config::LoadSettings(project_dir, agent_dir, false);
    CHECK(loaded.merged.default_model == std::optional<std::string>{"gpt-5"});
    CHECK(loaded.merged.quiet_startup == "header");
    CHECK(loaded.merged.http_idle_timeout_ms ==
          std::optional<std::uint64_t>{0});
    CHECK(loaded.merged.fullscreen_wheel_scroll_lines == "100");
    CHECK(loaded.merged.terminal.hyperlinks ==
          std::optional<std::string>{"true"});
    CHECK(loaded.merged.terminal.images == std::optional<std::string>{"false"});
    CHECK(loaded.merged.terminal.true_color ==
          std::optional<std::string>{"auto"});
    CHECK(loaded.merged.editor_padding_x == 0);
    REQUIRE(loaded.diagnostics.size() == 1);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kWarning);
    CHECK(loaded.diagnostics[0].message.find("editorPaddingX") !=
          std::string::npos);
  }

  SUBCASE("malformed settings.json emits diagnostic without failing") {
    WriteFile(agent_dir + "/settings.json", "{ broken json");
    const auto loaded =
        pike::config::LoadSettings(project_dir, agent_dir, false);
    REQUIRE(loaded.diagnostics.size() == 1);
    CHECK(loaded.diagnostics[0].severity ==
          pike::config::DiagnosticSeverity::kError);
    CHECK(loaded.diagnostics[0].scope == "settings");
  }
}

TEST_CASE(
    "Config UpdateUserSettings: creates, patches, and preserves untouched "
    "user, excluded pi, and unknown keys") {
  TempDir tmp;
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string project_dir = tmp.Path() + "/project";

  // Empty agent_dir is rejected with kInvalidArgument.
  const auto bad = pike::config::UpdateUserSettings("", {});
  CHECK_FALSE(bad.has_value());
  CHECK(bad.error().code == pike::ErrorCode::kInvalidArgument);

  // Seed existing user settings with supported, excluded pi, and unknown keys.
  WriteFile(agent_dir + "/settings.json", R"({
    "defaultModel": "claude-sonnet",
    "compaction": {"reserveTokens": 12000},
    "extensions": ["./ext.ts"],
    "customUserNote": "keep-me"
  })");

  pike::config::UserSettingsPatch patch;
  patch.theme = "dark";
  patch.default_thinking_level = "high";
  patch.tui_mode = "regular";
  patch.hide_thinking_block = true;
  patch.steering_mode = pike::config::QueueDeliveryMode::kAll;
  patch.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
  patch.auto_compaction_enabled = false;
  patch.auto_retry_enabled = false;
  patch.show_images = false;
  patch.clear_on_shrink = true;
  patch.show_hardware_cursor = true;
  patch.enabled_models = std::vector<std::string>{"anthropic/*", "openai/*"};

  const auto st = pike::config::UpdateUserSettings(agent_dir, patch);
  REQUIRE(st.has_value());

  const auto loaded = pike::config::LoadSettings(project_dir, agent_dir, false);
  CHECK(loaded.merged.default_model ==
        std::optional<std::string>{"claude-sonnet"});
  CHECK(loaded.merged.theme == std::optional<std::string>{"dark"});
  CHECK(loaded.merged.default_thinking_level ==
        std::optional<std::string>{"high"});
  CHECK(loaded.merged.tui_mode == "regular");
  CHECK(loaded.merged.hide_thinking_block);
  CHECK(loaded.merged.steering_mode == pike::config::QueueDeliveryMode::kAll);
  CHECK(loaded.merged.follow_up_mode == pike::config::QueueDeliveryMode::kAll);
  CHECK_FALSE(loaded.merged.compaction.enabled);
  CHECK(loaded.merged.compaction.reserve_tokens == 12000);
  CHECK_FALSE(loaded.merged.retry.enabled);
  CHECK_FALSE(loaded.merged.terminal.show_images);
  CHECK(loaded.merged.terminal.clear_on_shrink);
  CHECK(loaded.merged.show_hardware_cursor == std::optional<bool>{true});
  CHECK(loaded.merged.enabled_models ==
        std::vector<std::string>{"anthropic/*", "openai/*"});
  // Excluded `extensions` produces no warning; preserved `customUserNote`
  // remains on disk and surfaces cleanly as the lone warning.
  REQUIRE(loaded.diagnostics.size() == 1);
  CHECK(loaded.diagnostics[0].message.find("customUserNote") !=
        std::string::npos);

  // Verify raw file preserved `extensions` and `customUserNote`.
  std::FILE* f = std::fopen((agent_dir + "/settings.json").c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string raw(4096, '\0');
  const std::size_t n = std::fread(raw.data(), 1, raw.size(), f);
  REQUIRE(std::fclose(f) == 0);
  raw.resize(n);
  CHECK(raw.find("\"extensions\"") != std::string::npos);
  CHECK(raw.find("\"customUserNote\"") != std::string::npos);
}

TEST_CASE(
    "Config ProjectTrust: trust.json, ancestor lookup, resource detection, and "
    "precedence") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string parent = tmp.Path() + "/repos";
  const std::string proj = parent + "/app";
  const std::string sub = proj + "/src";
  std::error_code ec;
  fs::create_directories(fs::path{sub}, ec);
  REQUIRE(!ec);

  // Clean workspace with no trust-requiring project resources -> trusted by
  // default.
  CHECK_FALSE(pike::config::HasTrustRequiringProjectResources(proj));
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
    });
    CHECK(res.trusted);
    CHECK_FALSE(res.has_trust_requiring_resources);
  }

  // $HOME/.agents/skills is a user resource, never triggers project trust.
  WriteFile(tmp.Path() + "/home/.agents/skills/user-skill/SKILL.md",
            "---\ndescription: user skill\n---\nbody\n");
  CHECK_FALSE(
      pike::config::HasTrustRequiringProjectResources(tmp.Path() + "/home"));

  // .pike/extensions is outside Pike's scope (ADR-0008) and must not trigger
  // Project Trust.
  WriteFile(proj + "/.pike/extensions/demo.ts", "// ignored\n");
  CHECK_FALSE(pike::config::HasTrustRequiringProjectResources(proj));

  // Adding .pike/settings.json triggers trust gating.
  WriteFile(proj + "/.pike/settings.json", R"({"defaultModel":"gpt-5"})");
  CHECK(pike::config::HasTrustRequiringProjectResources(proj));

  // Non-interactive ask -> untrusted by default.
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
        .has_ui = false,
    });
    CHECK_FALSE(res.trusted);
    CHECK(res.has_trust_requiring_resources);
  }

  // defaultProjectTrust: "always" unlocks untrusted workspace.
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK(res.trusted);
  }

  // CLI --approve / --no-approve overrides everything.
  {
    const auto approve = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .trust_override = true,
        .default_project_trust = pike::config::DefaultProjectTrust::kNever,
    });
    CHECK(approve.trusted);

    const auto deny = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .trust_override = false,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK_FALSE(deny.trusted);
  }

  // Persisting trust on parent in trust.json applies to child directories.
  pike::config::ProjectTrustStore store{agent_dir};
  REQUIRE(store.Set(parent, pike::config::TrustDecision::kTrusted).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kNever,
    });
    CHECK(res.trusted);
    CHECK(res.saved_decision == pike::config::TrustDecision::kTrusted);
  }

  // Explicit untrust on child overrides trusted parent.
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUntrusted).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
        .default_project_trust = pike::config::DefaultProjectTrust::kAlways,
    });
    CHECK_FALSE(res.trusted);
    CHECK(res.saved_decision == pike::config::TrustDecision::kUntrusted);
  }

  // Clearing child decision falls back to trusted parent.
  REQUIRE(store.Set(proj, pike::config::TrustDecision::kUndecided).has_value());
  {
    const auto res = pike::config::ResolveProjectTrust({
        .cwd = proj,
        .agent_dir = agent_dir,
    });
    CHECK(res.trusted);
  }
}

TEST_CASE(
    "Config ContextFiles & SystemPrompt: discovery precedence, trust gating, "
    "and section deltas") {
  TempDir tmp;
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string root_dir = tmp.Path() + "/ws";
  const std::string sub_dir = root_dir + "/pkg";

  WriteFile(agent_dir + "/AGENTS.md", "global agents");
  WriteFile(root_dir + "/CLAUDE.md", "root claude");
  WriteFile(root_dir + "/AGENTS.md", "root agents");
  WriteFile(sub_dir + "/AGENTS.md", "sub agents");
  WriteFile(sub_dir + "/AGENTS.override.md", "sub override");

  const auto files = pike::config::DiscoverContextFiles(sub_dir, agent_dir);
  REQUIRE(files.size() == 3);
  // Order: <agent-dir> first, then root down to cwd.
  CHECK(files[0].path == agent_dir + "/AGENTS.md");
  CHECK(files[0].content == "global agents");
  // AGENTS.md wins over CLAUDE.md in root_dir.
  CHECK(files[1].path == root_dir + "/AGENTS.md");
  CHECK(files[1].content == "root agents");
  // AGENTS.override.md wins over AGENTS.md in sub_dir.
  CHECK(files[2].path == sub_dir + "/AGENTS.override.md");
  CHECK(files[2].content == "sub override");

  // SYSTEM.md & APPEND_SYSTEM.md trust gating.
  WriteFile(agent_dir + "/SYSTEM.md", "user system");
  WriteFile(sub_dir + "/.pike/SYSTEM.md", "project system");
  WriteFile(agent_dir + "/APPEND_SYSTEM.md", "user append");
  WriteFile(sub_dir + "/.pike/APPEND_SYSTEM.md", "project append");

  CHECK(pike::config::DiscoverSystemPromptFile(sub_dir, agent_dir, false) ==
        std::optional<std::string>{agent_dir + "/SYSTEM.md"});
  CHECK(pike::config::DiscoverSystemPromptFile(sub_dir, agent_dir, true) ==
        std::optional<std::string>{sub_dir + "/.pike/SYSTEM.md"});
  CHECK(
      pike::config::DiscoverAppendSystemPromptFile(sub_dir, agent_dir, false) ==
      std::optional<std::string>{agent_dir + "/APPEND_SYSTEM.md"});
  CHECK(
      pike::config::DiscoverAppendSystemPromptFile(sub_dir, agent_dir, true) ==
      std::optional<std::string>{sub_dir + "/.pike/APPEND_SYSTEM.md"});

  // Structured sections + incremental diff.
  const auto sec1 = pike::config::BuildSystemPromptSections({
      .append_system_prompt = "extra v1",
      .cwd = sub_dir,
      .context_files = files,
  });
  const auto sec2 = pike::config::BuildSystemPromptSections({
      .append_system_prompt = "extra v2",
      .cwd = sub_dir,
      .context_files = files,
  });
  const auto deltas = pike::config::DiffSystemPromptSections(sec1, sec2);
  REQUIRE(deltas.size() == 1);
  CHECK(deltas[0].name == "addendum");
  REQUIRE(deltas[0].value.has_value());
  CHECK(deltas[0].value->find("extra v2") != std::string::npos);
}

TEST_CASE(
    "Config Skills: discovery, trust gating, XML prompt formatting, and "
    "/skill: expansion") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string repo = tmp.Path() + "/repo";
  const std::string cwd = repo + "/sub";
  std::error_code ec;
  fs::create_directories(fs::path{repo + "/.git"}, ec);
  fs::create_directories(fs::path{cwd}, ec);

  WriteFile(agent_dir + "/skills/user-tool/SKILL.md",
            "---\nname: user-tool\ndescription: User skill desc\n---\n# "
            "User\nDo user stuff.");
  WriteFile(cwd + "/.pike/skills/proj-tool/SKILL.md",
            "---\nname: proj-tool\ndescription: Project skill desc\n---\n# "
            "Project\nDo project stuff.");
  WriteFile(repo + "/.agents/skills/shared-agent/SKILL.md",
            "---\nname: shared-agent\ndescription: Ancestor agents "
            "skill\n---\n# Shared\nDo shared stuff.");
  WriteFile(agent_dir + "/skills/hidden-skill/SKILL.md",
            "---\nname: hidden-skill\ndescription: Manual "
            "only\ndisable-model-invocation: true\n---\nManual body.");

  SUBCASE("untrusted excludes .pike/skills and ancestor .agents/skills") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .agent_dir = agent_dir,
        .project_trusted = false,
        .include_defaults = true,
    });
    REQUIRE(res.skills.size() == 2);
    CHECK(res.skills[0].name == "hidden-skill");
    CHECK(res.skills[1].name == "user-tool");

    // disable-model-invocation hides skill from system prompt XML.
    const std::string xml = pike::config::FormatSkillsForPrompt(res.skills);
    CHECK(xml.find("<name>user-tool</name>") != std::string::npos);
    CHECK(xml.find("hidden-skill") == std::string::npos);
  }

  SUBCASE("trusted includes .pike/skills and ancestor .agents/skills") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .agent_dir = agent_dir,
        .project_trusted = true,
        .include_defaults = true,
    });
    REQUIRE(res.skills.size() == 4);
    CHECK(res.skills[0].name == "proj-tool");
    CHECK(res.skills[1].name == "shared-agent");

    // On-demand /skill:<name> expansion strips frontmatter and attaches args.
    const std::string expanded = pike::config::ExpandSkillCommand(
        "/skill:proj-tool fix tests", res.skills);
    CHECK(expanded.find("<skill name=\"proj-tool\"") != std::string::npos);
    CHECK(expanded.find("Do project stuff.") != std::string::npos);
    CHECK(expanded.find("fix tests") != std::string::npos);
    CHECK(expanded.find("description:") == std::string::npos);
  }

  SUBCASE("--no-skills still loads explicit --skill paths") {
    const auto res = pike::config::LoadSkills({
        .cwd = cwd,
        .agent_dir = agent_dir,
        .project_trusted = true,
        .include_defaults = false,
        .explicit_skill_paths = {cwd + "/.pike/skills/proj-tool"},
    });
    REQUIRE(res.skills.size() == 1);
    CHECK(res.skills[0].name == "proj-tool");
  }
}

TEST_CASE(
    "Config PromptTemplates: discovery, argument parsing, and non-recursive "
    "substitution") {
  TempDir tmp;
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string cwd = tmp.Path() + "/proj";

  WriteFile(
      agent_dir + "/prompts/review.md",
      "---\ndescription: Review code\nargument-hint: <file> [focus]\n---\n"
      "Review $1 focusing on ${2:-correctness}. All: $ARGUMENTS. Rest: ${@:2}. "
      "Slice: ${@:1:2}.");
  WriteFile(cwd + "/.pike/prompts/deploy.md", "Deploy ${1:-staging} with $@");

  // Untrusted ignores .pike/prompts.
  const auto untrusted = pike::config::LoadPromptTemplates({
      .cwd = cwd,
      .agent_dir = agent_dir,
      .project_trusted = false,
      .include_defaults = true,
  });
  REQUIRE(untrusted.templates.size() == 1);
  CHECK(untrusted.templates[0].name == "review");
  CHECK(untrusted.templates[0].description == "Review code");
  CHECK(untrusted.templates[0].argument_hint ==
        std::optional<std::string>{"<file> [focus]"});

  // Trusted includes .pike/prompts.
  const auto trusted = pike::config::LoadPromptTemplates({
      .cwd = cwd,
      .agent_dir = agent_dir,
      .project_trusted = true,
      .include_defaults = true,
  });
  REQUIRE(trusted.templates.size() == 2);

  // Positional + default + slice + bash quoting + non-recursive expansion.
  CHECK(pike::config::ExpandPromptTemplate("/review main.cpp",
                                           trusted.templates) ==
        "Review main.cpp focusing on correctness. All: main.cpp. Rest: . "
        "Slice: main.cpp.");
  CHECK(pike::config::ExpandPromptTemplate(
            R"(/review "src/a b.cpp" security perf)", trusted.templates) ==
        "Review src/a b.cpp focusing on security. All: src/a b.cpp security "
        "perf. Rest: security perf. Slice: src/a b.cpp security.");
  // Non-recursive: $2 inside arg 1 is NOT re-expanded.
  CHECK(pike::config::ExpandPromptTemplate(R"(/review "$2" second)",
                                           trusted.templates) ==
        "Review $2 focusing on second. All: $2 second. Rest: second. Slice: $2 "
        "second.");
}

TEST_CASE(
    "Config ResourceLoader: untrusted gating, always-on Context Files, and "
    "atomic Reload") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string cwd = tmp.Path() + "/workspace";

  WriteFile(cwd + "/AGENTS.md", "workspace context v1");
  WriteFile(cwd + "/.pike/settings.json",
            R"({"defaultModel":"project-model"})");
  WriteFile(cwd + "/.pike/SYSTEM.md", "project system");
  WriteFile(cwd + "/.pike/APPEND_SYSTEM.md", "project append");
  WriteFile(cwd + "/.pike/skills/p-skill/SKILL.md",
            "---\ndescription: project skill\n---\nbody");
  WriteFile(cwd + "/.pike/prompts/p-prompt.md", "project prompt $1");
  WriteFile(cwd + "/.pike/themes/p-theme.json", R"({"name":"proj-dark"})");
  WriteFile(cwd + "/.agents/skills/a-skill/SKILL.md",
            "---\ndescription: agents skill\n---\nbody");
  WriteFile(agent_dir + "/keybindings.json", R"({"interrupt":"escape"})");

  pike::config::ResourceLoader loader({
      .cwd = cwd,
      .agent_dir = agent_dir,
  });

  // Untrusted: Context Files still load; every trust-gated resource stays
  // blocked.
  auto snap1 = loader.Reload();
  REQUIRE(snap1.has_value());
  CHECK_FALSE(snap1->trust.trusted);
  REQUIRE(snap1->context_files.size() == 1);
  CHECK(snap1->context_files[0].content == "workspace context v1");
  CHECK_FALSE(snap1->settings.merged.default_model.has_value());
  CHECK_FALSE(snap1->system_prompt.has_value());
  CHECK(snap1->append_system_prompt.empty());
  CHECK(snap1->skills.empty());
  CHECK(snap1->prompt_templates.empty());
  CHECK(snap1->themes.empty());
  CHECK(snap1->keybindings.exists);

  // Grant trust via trust.json and edit AGENTS.md, then Reload().
  pike::config::ProjectTrustStore store{agent_dir};
  REQUIRE(store.Set(cwd, pike::config::TrustDecision::kTrusted).has_value());
  WriteFile(cwd + "/AGENTS.md", "workspace context v2");

  auto snap2 = loader.Reload();
  REQUIRE(snap2.has_value());
  CHECK(snap2->trust.trusted);
  REQUIRE(snap2->context_files.size() == 1);
  CHECK(snap2->context_files[0].content == "workspace context v2");
  CHECK(snap2->settings.merged.default_model ==
        std::optional<std::string>{"project-model"});
  CHECK(snap2->system_prompt == std::optional<std::string>{"project system"});
  REQUIRE(snap2->append_system_prompt.size() == 1);
  CHECK(snap2->append_system_prompt[0] == "project append");
  CHECK(snap2->skills.size() == 2);
  CHECK(snap2->prompt_templates.size() == 1);
  CHECK(snap2->themes.size() == 1);

  // --no-context-files skips Context Files even when trusted.
  pike::config::ResourceLoader no_ctx_loader({
      .cwd = cwd,
      .agent_dir = agent_dir,
      .no_context_files = true,
  });
  auto snap3 = no_ctx_loader.Reload();
  REQUIRE(snap3.has_value());
  CHECK(snap3->context_files.empty());
}

TEST_CASE(
    "Config ResourceLoader: merges user and project settings.json resource "
    "path arrays relative to each config base") {
  TempDir tmp;
  ScopedEnv home_env{"HOME", tmp.Path() + "/home"};
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::string cwd = tmp.Path() + "/workspace";

  WriteFile(agent_dir + "/extra-skills/u-extra/SKILL.md",
            "---\ndescription: user extra skill\n---\nbody");
  WriteFile(agent_dir + "/extra-prompts/u-extra.md", "user extra prompt");
  WriteFile(agent_dir + "/settings.json",
            R"({"skills":["extra-skills"],"prompts":["extra-prompts"]})");

  WriteFile(cwd + "/.pike/extra-skills/p-extra/SKILL.md",
            "---\ndescription: project extra skill\n---\nbody");
  WriteFile(cwd + "/.pike/extra-prompts/p-extra.md", "project extra prompt");
  WriteFile(cwd + "/.pike/settings.json",
            R"({"skills":["extra-skills"],"prompts":["extra-prompts"]})");

  pike::config::ResourceLoader loader({
      .cwd = cwd,
      .agent_dir = agent_dir,
      .project_trust_override = true,
  });
  auto snap = loader.Reload();
  REQUIRE(snap.has_value());

  bool has_user_skill = false;
  bool has_proj_skill = false;
  for (const auto& s : snap->skills) {
    if (s.name == "u-extra") has_user_skill = true;
    if (s.name == "p-extra") has_proj_skill = true;
  }
  CHECK(has_user_skill);
  CHECK(has_proj_skill);

  bool has_user_prompt = false;
  bool has_proj_prompt = false;
  for (const auto& p : snap->prompt_templates) {
    if (p.name == "u-extra") has_user_prompt = true;
    if (p.name == "p-extra") has_proj_prompt = true;
  }
  CHECK(has_user_prompt);
  CHECK(has_proj_prompt);
}
