#include "pike/cli/CliApp.hpp"

#include <format>
#include <utility>

#ifndef PIKE_VERSION_STRING
#define PIKE_VERSION_STRING "0.1.0"
#endif

namespace pike::cli {
namespace {

bool TryApplyFlag(const auto& flags, std::string_view arg) {
  for (const auto& flag : flags) {
    if ((!flag.long_name.empty() && arg == flag.long_name) ||
        (!flag.short_name.empty() && arg == flag.short_name)) {
      if (flag.target != nullptr) {
        *flag.target = true;
      }
      if (flag.callback) {
        flag.callback();
      }
      return true;
    }
  }
  return false;
}

Result<bool> TryApplyOption(const auto& options,
                            std::span<const std::string_view> args,
                            std::size_t& index) {
  const std::string_view arg = args[index];
  for (const auto& opt : options) {
    if ((!opt.long_name.empty() && arg == opt.long_name) ||
        (!opt.short_name.empty() && arg == opt.short_name)) {
      if (opt.optional_present != nullptr) {
        *opt.optional_present = true;
        if (index + 1 < args.size() && !args[index + 1].starts_with('-') &&
            !args[index + 1].starts_with('@')) {
          if (opt.target != nullptr) {
            *opt.target = std::string(args[index + 1]);
          }
          ++index;
        }
        return true;
      }
      if (index + 1 >= args.size()) {
        return Fail(ErrorCode::kInvalidArgument,
                    std::format("Option '{}' requires a value", arg));
      }
      if (opt.target != nullptr) {
        *opt.target = std::string(args[index + 1]);
      }
      if (opt.multi_target != nullptr) {
        opt.multi_target->emplace_back(args[index + 1]);
      }
      ++index;
      return true;
    }
    if (!opt.long_name.empty() && arg.starts_with(opt.long_name) &&
        arg.size() > opt.long_name.size() && arg[opt.long_name.size()] == '=') {
      const std::string_view val = arg.substr(opt.long_name.size() + 1);
      if (opt.optional_present != nullptr) {
        *opt.optional_present = true;
      }
      if (opt.target != nullptr) {
        *opt.target = std::string(val);
      }
      if (opt.multi_target != nullptr) {
        opt.multi_target->emplace_back(val);
      }
      return true;
    }
  }
  return false;
}

Result<bool> TryDispatchSubcommand(const auto& subcommands,
                                   std::span<const std::string_view> args,
                                   std::size_t index, CliParseResult& out) {
  const std::string_view arg = args[index];
  for (const auto& sub : subcommands) {
    if (arg != sub.name) {
      continue;
    }
    PIKE_ASSIGN_OR_RETURN(auto sub_res, sub.app->Parse(args.subspan(index)));
    if (sub_res.matched_subcommand.empty()) {
      sub_res.matched_subcommand = sub.name;
    } else {
      sub_res.matched_subcommand = sub.name + " " + sub_res.matched_subcommand;
    }
    out = std::move(sub_res);
    return true;
  }
  return false;
}

}  // namespace

CliApp::CliApp(std::string name, std::string description, std::string version)
    : name_(std::move(name)),
      description_(std::move(description)),
      version_(std::move(version)) {}

CliApp& CliApp::AddFlag(std::string long_name, std::string short_name,
                        std::string description, bool* target) {
  flags_.push_back(FlagDef{
      .long_name = std::move(long_name),
      .short_name = std::move(short_name),
      .description = std::move(description),
      .target = target,
  });
  return *this;
}

CliApp& CliApp::AddFlagCallback(std::string long_name, std::string short_name,
                                std::string description,
                                std::function<void()> callback) {
  flags_.push_back(FlagDef{
      .long_name = std::move(long_name),
      .short_name = std::move(short_name),
      .description = std::move(description),
      .target = nullptr,
      .callback = std::move(callback),
  });
  return *this;
}

CliApp& CliApp::AddOption(std::string long_name, std::string short_name,
                          std::string value_name, std::string description,
                          std::string* target) {
  options_.push_back(OptionDef{
      .long_name = std::move(long_name),
      .short_name = std::move(short_name),
      .value_name = std::move(value_name),
      .description = std::move(description),
      .target = target,
  });
  return *this;
}

CliApp& CliApp::AddMultiOption(std::string long_name, std::string short_name,
                               std::string value_name, std::string description,
                               std::vector<std::string>* target) {
  options_.push_back(OptionDef{
      .long_name = std::move(long_name),
      .short_name = std::move(short_name),
      .value_name = std::move(value_name),
      .description = std::move(description),
      .target = nullptr,
      .multi_target = target,
  });
  return *this;
}

CliApp& CliApp::AddOptionalOption(std::string long_name, std::string short_name,
                                  std::string value_name,
                                  std::string description, bool* present_target,
                                  std::string* value_target) {
  options_.push_back(OptionDef{
      .long_name = std::move(long_name),
      .short_name = std::move(short_name),
      .value_name = std::move(value_name),
      .description = std::move(description),
      .target = value_target,
      .multi_target = nullptr,
      .optional_present = present_target,
  });
  return *this;
}

CliApp& CliApp::AddSubcommand(std::string name, std::string description) {
  auto sub_app =
      std::make_unique<CliApp>(name_ + " " + name, description, version_);
  subcommands_.push_back(SubcommandDef{
      .name = std::move(name),
      .description = std::move(description),
      .app = std::move(sub_app),
  });
  return *subcommands_.back().app;
}

void CliApp::SetPositionalTarget(std::string value_name,
                                 std::string description,
                                 std::vector<std::string>* target) {
  positional_name_ = std::move(value_name);
  positional_description_ = std::move(description);
  positional_target_ = target;
}

Result<CliParseResult> CliApp::Parse(int argc, const char* const* argv) const {
  std::vector<std::string_view> args;
  if (argc > 0 && argv != nullptr) {
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      args.emplace_back(argv[i] != nullptr ? argv[i] : "");
    }
  }
  return Parse(std::span<const std::string_view>(args));
}

Result<CliParseResult> CliApp::Parse(
    std::span<const std::string_view> args) const {
  bool end_of_flags = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string_view arg = args[i];

    if (!end_of_flags && arg == "--") {
      end_of_flags = true;
      continue;
    }

    if (!end_of_flags && (arg == "-h" || arg == "--help")) {
      return CliParseResult{
          .action = CliParseAction::kHelp,
          .output = FormatHelp(),
      };
    }

    if (!end_of_flags && (arg == "-v" || arg == "--version")) {
      return CliParseResult{
          .action = CliParseAction::kVersion,
          .output = FormatVersion(),
      };
    }

    if (!end_of_flags && !arg.starts_with('-')) {
      CliParseResult sub_res;
      PIKE_ASSIGN_OR_RETURN(
          const bool dispatched,
          TryDispatchSubcommand(subcommands_, args, i, sub_res));
      if (dispatched) {
        return sub_res;
      }
    }

    if (!end_of_flags && arg.starts_with('-')) {
      if (TryApplyFlag(flags_, arg)) {
        continue;
      }
      PIKE_ASSIGN_OR_RETURN(const bool matched_option,
                            TryApplyOption(options_, args, i));
      if (matched_option) {
        continue;
      }
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Unknown option: '{}'", arg));
    }

    if (positional_target_ != nullptr) {
      positional_target_->emplace_back(arg);
    } else {
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Unexpected argument: '{}'", arg));
    }
  }

  return CliParseResult{
      .action = CliParseAction::kRun,
  };
}

std::string CliApp::FormatVersion() const {
  return std::format("{} {}", name_, version_);
}

std::string CliApp::FormatHelp() const {
  std::string out;
  if (!description_.empty()) {
    out += description_;
    out += "\n\n";
  }

  out += "Usage:\n  ";
  out += name_;
  out += " [OPTIONS]";
  if (!subcommands_.empty()) {
    out += " [SUBCOMMAND]";
  }
  if (!positional_name_.empty()) {
    out += " [";
    out += positional_name_;
    out += "...]";
  }
  out += "\n\nOptions:\n";
  out += "  -h, --help                 Show this help message and exit\n";
  out += "  -v, --version              Print version and exit\n";

  for (const auto& flag : flags_) {
    std::string names;
    if (!flag.short_name.empty()) {
      names += flag.short_name;
      names += ", ";
    } else {
      names += "    ";
    }
    names += flag.long_name;
    out += std::format("  {:<26} {}\n", names, flag.description);
  }

  for (const auto& opt : options_) {
    std::string names;
    if (!opt.short_name.empty()) {
      names += opt.short_name;
      names += ", ";
    } else {
      names += "    ";
    }
    names += opt.long_name;
    if (opt.optional_present != nullptr) {
      names += " [";
      names += opt.value_name;
      names += "]";
    } else {
      names += " <";
      names += opt.value_name;
      names += ">";
    }
    out += std::format("  {:<26} {}\n", names, opt.description);
  }

  if (!subcommands_.empty()) {
    out += "\nSubcommands:\n";
    for (const auto& sub : subcommands_) {
      out += std::format("  {:<26} {}\n", sub.name, sub.description);
    }
  }

  return out;
}

CliApp MakeDefaultPikeCli() {
  return CliApp("pike", "pike — deterministic C++23 coding-agent runtime",
                PIKE_VERSION_STRING);
}

}  // namespace pike::cli
