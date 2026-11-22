#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

enum class CliParseAction : std::uint8_t {
  kRun = 0,
  kHelp,
  kVersion,
};

struct CliParseResult {
  CliParseAction action{CliParseAction::kRun};
  std::string output{};
  std::string matched_subcommand{};
};

class CliApp {
 public:
  CliApp(std::string name, std::string description, std::string version);

  CliApp& AddFlag(std::string long_name, std::string short_name,
                  std::string description, bool* target);

  CliApp& AddFlagCallback(std::string long_name, std::string short_name,
                          std::string description,
                          std::function<void()> callback);

  CliApp& AddOption(std::string long_name, std::string short_name,
                    std::string value_name, std::string description,
                    std::string* target);

  CliApp& AddMultiOption(std::string long_name, std::string short_name,
                         std::string value_name, std::string description,
                         std::vector<std::string>* target);

  // Registers an option that takes an optional value (e.g.
  // `--list-models [search]`). Sets `*present_target = true` whenever matched;
  // consumes the following argument as `*value_target` only when it does not
  // start with '-' or '@' (or when supplied via `--opt=value`).
  CliApp& AddOptionalOption(std::string long_name, std::string short_name,
                            std::string value_name, std::string description,
                            bool* present_target, std::string* value_target);

  CliApp& AddSubcommand(std::string name, std::string description);

  void SetPositionalTarget(std::string value_name, std::string description,
                           std::vector<std::string>* target);

  [[nodiscard]] Result<CliParseResult> Parse(int argc,
                                             const char* const* argv) const;
  [[nodiscard]] Result<CliParseResult> Parse(
      std::span<const std::string_view> args) const;

  [[nodiscard]] std::string FormatHelp() const;
  [[nodiscard]] std::string FormatVersion() const;

 private:
  struct FlagDef {
    std::string long_name;
    std::string short_name;
    std::string description;
    bool* target{nullptr};
    std::function<void()> callback{};
  };

  struct OptionDef {
    std::string long_name;
    std::string short_name;
    std::string value_name;
    std::string description;
    std::string* target{nullptr};
    std::vector<std::string>* multi_target{nullptr};
    bool* optional_present{nullptr};
  };

  struct SubcommandDef {
    std::string name;
    std::string description;
    std::unique_ptr<CliApp> app;
  };

  std::string name_;
  std::string description_;
  std::string version_;
  std::vector<FlagDef> flags_;
  std::vector<OptionDef> options_;
  std::vector<SubcommandDef> subcommands_;
  std::string positional_name_;
  std::string positional_description_;
  std::vector<std::string>* positional_target_{nullptr};
};

[[nodiscard]] CliApp MakeDefaultPikeCli();

}  // namespace pike::cli
