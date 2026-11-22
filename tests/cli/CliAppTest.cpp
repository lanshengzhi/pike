#include <doctest/doctest.h>

#include "pike/cli/CliApp.hpp"

#include <array>
#include <string>
#include <string_view>
#include <vector>

TEST_CASE(
    "CliApp parses --version, --help, flags, options, subcommands, and "
    "errors") {
  SUBCASE("--version and -v return version output") {
    auto app = pike::cli::MakeDefaultPikeCli();
    const std::array<std::string_view, 2> args{"pike", "--version"};
    auto res = app.Parse(args);
    REQUIRE(res.has_value());
    CHECK(res->action == pike::cli::CliParseAction::kVersion);
    CHECK(res->output.find("pike ") == 0);

    const std::array<std::string_view, 2> short_args{"pike", "-v"};
    auto short_res = app.Parse(short_args);
    REQUIRE(short_res.has_value());
    CHECK(short_res->action == pike::cli::CliParseAction::kVersion);
    CHECK(short_res->output == res->output);
  }

  SUBCASE("--help and -h return formatted usage") {
    auto app = pike::cli::MakeDefaultPikeCli();
    const std::array<std::string_view, 2> args{"pike", "--help"};
    auto res = app.Parse(args);
    REQUIRE(res.has_value());
    CHECK(res->action == pike::cli::CliParseAction::kHelp);
    CHECK(res->output.find("Usage:") != std::string::npos);
    CHECK(res->output.find("--version") != std::string::npos);
    CHECK(res->output.find("--help") != std::string::npos);
  }

  SUBCASE("custom flags, options, positionals, and subcommands") {
    pike::cli::CliApp app{"pike", "Pike coding-agent runtime", "0.1.0"};
    bool print_mode = false;
    std::string model;
    std::vector<std::string> positionals;
    app.AddFlag("--print", "-p", "Run in non-interactive print mode",
                &print_mode);
    app.AddOption("--model", "-m", "MODEL", "Model identifier", &model);
    app.SetPositionalTarget("PROMPT", "Prompt text", &positionals);
    auto& sessions = app.AddSubcommand("sessions", "Manage sessions");
    bool json = false;
    sessions.AddFlag("--json", "", "JSON output", &json);

    const std::array<std::string_view, 5> args{"pike", "-p", "--model=gpt-5",
                                               "hello", "world"};
    auto res = app.Parse(args);
    REQUIRE(res.has_value());
    if (!res.has_value()) {
      return;
    }
    CHECK(res->action == pike::cli::CliParseAction::kRun);
    CHECK(print_mode == true);
    CHECK(model == "gpt-5");
    REQUIRE(positionals.size() == 2);
    if (positionals.size() == 2) {
      CHECK(positionals[0] == "hello");
      CHECK(positionals[1] == "world");
    }

    const std::array<std::string_view, 3> sub_args{"pike", "sessions",
                                                   "--json"};
    auto sub_res = app.Parse(sub_args);
    REQUIRE(sub_res.has_value());
    CHECK(sub_res->action == pike::cli::CliParseAction::kRun);
    CHECK(sub_res->matched_subcommand == "sessions");
    CHECK(json == true);
  }

  SUBCASE("-- stops option parsing and keeps ordered prompt positionals") {
    pike::cli::CliApp app{"pike", "Pike coding-agent runtime", "0.1.0"};
    bool print_mode = false;
    std::vector<std::string> positionals;
    app.AddFlag("--print", "-p", "Print mode", &print_mode);
    app.SetPositionalTarget("prompt", "Prompt text", &positionals);

    const std::array<std::string_view, 6> args{"pike", "--print", "first",
                                               "--",   "-second", "third"};
    auto res = app.Parse(args);
    REQUIRE(res.has_value());
    CHECK(print_mode == true);
    REQUIRE(positionals.size() == 3);
    CHECK(positionals[0] == "first");
    CHECK(positionals[1] == "-second");
    CHECK(positionals[2] == "third");
  }

  SUBCASE(
      "unknown flag and missing option value return InvalidArgument error") {
    auto app = pike::cli::MakeDefaultPikeCli();
    const std::array<std::string_view, 2> unknown_args{"pike",
                                                       "--does-not-exist"};
    auto res = app.Parse(unknown_args);
    REQUIRE(!res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(res.error().Format().find("Error[InvalidArgument]") == 0);

    pike::cli::CliApp opt_app{"pike", "desc", "0.1.0"};
    std::string model;
    opt_app.AddOption("--model", "-m", "MODEL", "Model", &model);
    const std::array<std::string_view, 2> missing_val{"pike", "--model"};
    auto res2 = opt_app.Parse(missing_val);
    REQUIRE(!res2.has_value());
    CHECK(res2.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("repeatable multi-options and flag callbacks preserve order") {
    pike::cli::CliApp app{"pike", "desc", "0.1.0"};
    std::vector<std::string> skills;
    std::optional<bool> approved;
    app.AddMultiOption("--skill", "", "PATH", "Skill path", &skills)
        .AddFlagCallback("--approve", "-a", "Trust project",
                         [&approved]() { approved = true; })
        .AddFlagCallback("--no-approve", "-na", "Untrust project",
                         [&approved]() { approved = false; });

    const std::array<std::string_view, 7> args{
        "pike", "--skill", "a", "--skill=b", "-a", "-na", "--skill",
    };
    // Missing trailing value fails cleanly.
    CHECK_FALSE(app.Parse(args).has_value());

    skills.clear();
    approved.reset();
    const std::array<std::string_view, 7> ok_args{
        "pike", "--skill", "a", "--skill=b", "-a", "-na", "--approve",
    };
    auto ok = app.Parse(ok_args);
    REQUIRE(ok.has_value());
    CHECK(skills == std::vector<std::string>{"a", "b"});
    CHECK(approved == std::optional<bool>{true});
  }

  SUBCASE("optional-value options handle bare, spaced, and = forms") {
    pike::cli::CliApp app{"pike", "desc", "0.1.0"};
    bool list_models = false;
    std::string search;
    bool offline = false;
    app.AddOptionalOption("--list-models", "", "SEARCH", "List models",
                          &list_models, &search)
        .AddFlag("--offline", "", "Offline mode", &offline);

    // Bare flag followed by another flag does not consume the flag.
    {
      const std::array<std::string_view, 3> args{"pike", "--list-models",
                                                 "--offline"};
      auto res = app.Parse(args);
      REQUIRE(res.has_value());
      CHECK(list_models == true);
      CHECK(search.empty());
      CHECK(offline == true);
    }

    // Spaced search value.
    list_models = false;
    search.clear();
    offline = false;
    {
      const std::array<std::string_view, 3> args{"pike", "--list-models",
                                                 "sonnet"};
      auto res = app.Parse(args);
      REQUIRE(res.has_value());
      CHECK(list_models == true);
      CHECK(search == "sonnet");
    }

    // `=value` form.
    list_models = false;
    search.clear();
    {
      const std::array<std::string_view, 2> args{"pike",
                                                 "--list-models=claude"};
      auto res = app.Parse(args);
      REQUIRE(res.has_value());
      CHECK(list_models == true);
      CHECK(search == "claude");
    }
  }
}
