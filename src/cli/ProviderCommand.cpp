#include "pike/cli/ListModelsCommand.hpp"
#include "pike/cli/ProviderCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/OAuthLogin.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Task.hpp"

#include <fcntl.h>
#include <sys/epoll.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::cli {
namespace provider_cmd {

using detail::ArgKind;
using detail::ArgSpec;
using detail::EmitErr;
using detail::EmitOut;
using detail::JoinStrings;
using detail::ParseArgs;
using pike::ToLowerAscii;
using pike::TrimAscii;
using pike::ai::AddProviderRequest;
using pike::ai::CandidateProviderTarget;
using pike::ai::ProbeOptions;
using pike::ai::ProviderAuthMode;
using pike::ai::ProviderProbeResult;
using pike::ai::ProviderProtocol;
using pike::ai::ProviderUrlCheck;
using pike::ai::SavedProviderTarget;

struct CliModelRuntime {
  pike::EventLoop loop{};
  pike::HttpClient http{pike::HttpClient::CreateUntraced(loop)};
  std::unique_ptr<pike::ai::ModelRuntime> runtime{};

  CliModelRuntime() = default;
  ~CliModelRuntime() = default;
  CliModelRuntime(const CliModelRuntime&) = delete;
  CliModelRuntime& operator=(const CliModelRuntime&) = delete;
  CliModelRuntime(CliModelRuntime&&) = delete;
  CliModelRuntime& operator=(CliModelRuntime&&) = delete;

  [[nodiscard]] pike::ai::ModelRuntime& Runtime() noexcept { return *runtime; }
  [[nodiscard]] static pike::Result<std::unique_ptr<CliModelRuntime>> Open(
      pike::ai::OpenOptions options = {}) {
    auto host = std::make_unique<CliModelRuntime>();
    PIKE_ASSIGN_OR_RETURN(
        auto rt, pike::ai::ModelRuntime::Open(host->http, std::move(options)));
    host->runtime = std::make_unique<pike::ai::ModelRuntime>(std::move(rt));
    return host;
  }
};

template <typename T>
pike::Result<T> RunTaskSync(pike::EventLoop& loop,
                            pike::Task<pike::Result<T>> task,
                            std::chrono::milliseconds timeout) {
  std::optional<pike::Result<T>> result;
  pike::AsyncOp op = pike::StartTask(
      loop, std::move(task), [&](pike::Result<T> r) { result = std::move(r); });
  if (!result && op.op != 0) {
    if (const auto p = loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
        !p) {
      op.Cancel();
      return std::unexpected(p.error());
    }
  }
  if (!result) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "async CLI operation finished without a result");
  }
  return std::move(*result);
}

std::string_view ProtocolDisplayName(
    const pike::ai::ProviderStatus& st) noexcept {
  if (st.protocol) return pike::ai::ProviderProtocolName(*st.protocol);
  return !st.protocol_name.empty() ? std::string_view{st.protocol_name}
                                   : std::string_view{"<invalid>"};
}

void EmitInactiveProviders(std::span<const pike::ai::ProviderStatus> statuses,
                           bool include_auth_and_url, bool dim_ansi) {
  std::vector<std::vector<std::string>> rows;
  bool any_invalid_proto = false;
  for (const auto& st : statuses) {
    if (st.ready) continue;
    any_invalid_proto |= !st.protocol.has_value();
    std::string tail =
        include_auth_and_url
            ? pike::StrCat(
                  {pike::ai::ProviderAuthSourceName(st.auth_source), "  ",
                   st.base_url,
                   st.missing_reason.empty()
                       ? ""
                       : pike::StrCat({"  (", st.missing_reason, ")"})})
            : st.missing_reason;
    rows.push_back({st.name, st.is_preset ? "preset" : "configured",
                    std::string{ProtocolDisplayName(st)}, std::move(tail)});
  }
  if (rows.empty()) return;
  EmitOut("");
  EmitOut(any_invalid_proto
              ? "Inactive providers (missing credentials or invalid "
                "configuration):"
              : "Inactive providers (missing credentials):");
  for (std::string& line : detail::FormatTableLines(rows, "  ", false)) {
    while (line.size() >= 2 && line.ends_with("  "))
      line.resize(line.size() - 2);
    EmitOut(dim_ansi ? ("\x1b[2m" + line + "\x1b[0m") : line);
  }
}

constexpr std::string_view kHelpText =
    "Usage:\n"
    "  pike provider list [--json]\n"
    "  pike provider add                                   (interactive "
    "wizard)\n"
    "  pike provider add <name> [--url <url>] [--protocol <proto>]\n"
    "                    [--api-key-stdin | --api-key-env <VAR> | --no-auth]\n"
    "                    [--allow-insecure-http] [--default-model <id>]\n"
    "  pike provider login <name> [--api-key-stdin]\n"
    "  pike provider login <name> --oauth [--no-browser] [--device-code]\n"
    "                      [--redirect-url <url>] [--timeout <seconds>]\n"
    "  pike provider logout <name>\n"
    "  pike provider remove <name>\n"
    "  pike provider test <name>\n"
    "  pike provider print-api-key <name>\n"
    "  pike provider print-bearer-token <name> [--min-expiry <seconds>]\n\n"
    "Protocols:\n"
    "  openai_chat_completions, anthropic_messages, openai_responses,\n"
    "  gemini_generate_content\n\n"
    "Security:\n"
    "  Plaintext --api-key <secret> is intentionally unsupported.\n"
    "  Pass secrets via --api-key-stdin, --api-key-env <VAR>, --oauth, or the "
    "masked prompt.\n";

constexpr std::string_view kPlaintextKeyError =
    "Error: plaintext --api-key is not supported to avoid exposing secrets "
    "in shell history or process listings; use --api-key-stdin, "
    "--api-key-env <VAR>, or the masked interactive prompt.";
constexpr std::string_view kWizardEof = "Error: aborted provider setup (EOF)";
constexpr ProbeOptions kProbeOpts{
    .save_cache = true,
    .connect_timeout = std::chrono::milliseconds{3000},
    .total_timeout = std::chrono::milliseconds{10000},
};
constexpr std::chrono::milliseconds kProbeWaitBudget{12000};

bool IsEnvVarNonEmpty(const std::string& name) noexcept {
  const char* raw = name.empty() ? nullptr : std::getenv(name.c_str());
  return raw != nullptr && raw[0] != '\0';
}

bool IsStdinTty() noexcept { return ::isatty(STDIN_FILENO) != 0; }

struct ScopedEchoOff {
  int fd_{-1};
  termios saved_{};
  bool active_{false};
  explicit ScopedEchoOff(int fd) noexcept : fd_(fd) {
    if (fd_ >= 0 && ::isatty(fd_) != 0 && ::tcgetattr(fd_, &saved_) == 0) {
      termios next = saved_;
      next.c_lflag &= ~static_cast<tcflag_t>(ECHO);
      active_ = ::tcsetattr(fd_, TCSANOW, &next) == 0;
    }
  }
  ~ScopedEchoOff() {
    if (active_) (void)::tcsetattr(fd_, TCSANOW, &saved_);
  }
  ScopedEchoOff(const ScopedEchoOff&) = delete;
  ScopedEchoOff& operator=(const ScopedEchoOff&) = delete;
  ScopedEchoOff(ScopedEchoOff&&) = delete;
  ScopedEchoOff& operator=(ScopedEchoOff&&) = delete;
};

std::optional<std::string> PromptLine(std::string_view prompt, bool masked,
                                      std::string_view eof_err = {}) {
  std::fwrite(prompt.data(), 1, prompt.size(), stdout);
  std::fflush(stdout);
  const bool mask = masked && IsStdinTty();
  std::optional<ScopedEchoOff> guard;
  if (mask) guard.emplace(STDIN_FILENO);
  std::string line;
  std::array<char, 512> buf{};
  bool read_any = false;
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), stdin) !=
         nullptr) {
    read_any = true;
    line.append(buf.data());
    if (!line.empty() && line.back() == '\n') {
      line.pop_back();
      break;
    }
  }
  if (mask) {
    std::fputc('\n', stdout);
    std::fflush(stdout);
  }
  if (!read_any) {
    if (!eof_err.empty()) EmitErr(eof_err);
    return std::nullopt;
  }
  if (!line.empty() && line.back() == '\r') line.pop_back();
  return line;
}

bool PromptYes(std::string_view prompt) {
  auto line = PromptLine(prompt, false);
  if (!line) return false;
  const std::string lower = ToLowerAscii(TrimAscii(*line));
  return lower == "y" || lower == "yes";
}

std::string ReadTrimmedStdin() {
  auto raw = detail::ReadAllFromFd(STDIN_FILENO, "stdin");
  return raw ? std::string{TrimAscii(*raw)} : std::string{};
}

std::optional<std::size_t> ParseOneBasedIndex(std::string_view text,
                                              std::size_t max_val) {
  const auto val = detail::ParseUnsignedInt<std::size_t>(TrimAscii(text));
  return (val && *val >= 1 && *val <= max_val) ? val : std::nullopt;
}

ArgSpec RejectPlaintextKeySpec() {
  return ArgSpec::ValueCb(
      "--api-key",
      [](std::string_view) {
        return Fail(ErrorCode::kInvalidArgument,
                    std::string{kPlaintextKeyError});
      },
      ArgKind::kOptionalValue);
}

void PrintProbeSuccess(const ProviderProbeResult& probe) {
  EmitOut(pike::StrCat({"Probed ", probe.endpoint_url, ": HTTP ",
                        std::to_string(probe.http_status), " (",
                        std::to_string(probe.latency_ms), "ms), ",
                        std::to_string(probe.model_count), " model(s)"}));
  if (!probe.sample_model_ids.empty()) {
    EmitOut("  samples: " + JoinStrings(probe.sample_model_ids, ", "));
  }
}

void PrintProbeFailure(std::string_view name,
                       const ProviderProbeResult& probe) {
  std::string msg = pike::StrCat(
      {"Error: live /models probe failed for provider '", name, "'"});
  if (!probe.endpoint_url.empty()) {
    msg += " (" + probe.endpoint_url;
    if (probe.http_status > 0)
      msg += ", HTTP " + std::to_string(probe.http_status);
    msg += ", " + std::to_string(probe.latency_ms) + "ms)";
  }
  if (!probe.error_message.empty()) msg += ": " + probe.error_message;
  EmitErr(msg);
}

bool CanProbeAuth(const pike::ai::ModelRuntime& rt, ProviderAuthMode mode,
                  const std::string& api_key_env) {
  return !rt.Catalog().IsOffline() &&
         (mode == ProviderAuthMode::kStoredKey ||
          mode == ProviderAuthMode::kNoAuth ||
          (mode == ProviderAuthMode::kEnvVar && IsEnvVarNonEmpty(api_key_env)));
}

template <typename TargetT>
pike::Result<ProviderProbeResult> RunProbe(CliModelRuntime& cli_rt,
                                           TargetT target) {
  return RunTaskSync(
      cli_rt.loop,
      cli_rt.Runtime().Providers().Probe(std::move(target), kProbeOpts),
      kProbeWaitBudget);
}

int SaveAndPrintProvider(pike::ai::ModelRuntime& rt,
                         const AddProviderRequest& req) {
  auto saved = rt.Providers().Add(req);
  if (!saved) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut(pike::StrCat({"Saved provider '", saved->name, "' (",
                        pike::ai::ProviderProtocolName(saved->protocol), " -> ",
                        saved->base_url, ") to ", saved->config_path}));
  if (saved->credential_saved) {
    EmitOut("Stored API key in " + saved->credentials_path + " (mode 0600)");
  }
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // track optionals through pointer-member indirection.
  const auto& default_model = saved->default_model;
  if (default_model.has_value()) {
    EmitOut("Set default_model = " + *default_model);
  }
  return 0;
}

std::optional<int> OpenNamedProvider(std::span<const std::string_view> args,
                                     std::string_view subcmd,
                                     bool* api_key_stdin_out,
                                     std::string& name_out,
                                     std::unique_ptr<CliModelRuntime>& rt_out) {
  std::vector<ArgSpec> specs;
  if (api_key_stdin_out != nullptr) {
    specs.push_back(RejectPlaintextKeySpec());
    specs.push_back(ArgSpec::Flag("--api-key-stdin", api_key_stdin_out));
  }
  auto parsed = ParseArgs(args, specs);
  if (!parsed) {
    EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  if (parsed->positionals.empty()) {
    EmitErr(pike::StrCat(
        {"Error: pike provider ", subcmd, " requires a provider <name>"}));
    return 2;
  }
  if (parsed->positionals.size() > 1) {
    EmitErr("Error: unexpected argument '" + parsed->positionals[1] + "'");
    return 2;
  }
  name_out = std::move(parsed->positionals[0]);
  if (api_key_stdin_out != nullptr) {
    if (auto st = pike::ai::ValidateProviderName(name_out); !st) {
      EmitErr(pike::FormatError(st.error()));
      return 1;
    }
  }
  auto cli_rt = CliModelRuntime::Open();
  if (!cli_rt) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  rt_out = std::move(*cli_rt);
  return std::nullopt;
}

int CmdList(std::span<const std::string_view> args) {
  bool json_mode = false;
  const std::array<ArgSpec, 1> specs = {ArgSpec::Flag("--json", &json_mode)};
  auto parsed = ParseArgs(args, specs,
                          {.allow_equals = false, .allow_positionals = false});
  if (!parsed) {
    EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  auto cli_rt = CliModelRuntime::Open();
  if (!cli_rt) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  const auto catalog = (*cli_rt)->Runtime().Catalog();
  for (const auto& w : catalog.Diagnostics()) EmitErr("Warning: " + w);

  const auto providers = catalog.ProviderStatuses();
  if (json_mode) {
    pike::json::Writer w;
    w.BeginObject();
    if (const auto dm = catalog.DefaultModel(); !dm.empty()) {
      w.Field("default_model", dm);
    }
    w.BeginArray("providers");
    for (const auto& st : providers) {
      w.BeginObject();
      w.Field("name", st.name);
      w.Field("protocol", st.protocol
                              ? pike::ai::ProviderProtocolName(*st.protocol)
                              : std::string_view{st.protocol_name});
      w.Field("base_url", st.base_url);
      w.Field("endpoint_url", st.endpoint_url);
      w.Field("is_preset", st.is_preset);
      w.Field("configured", st.configured);
      w.Field("ready", st.ready);
      w.Field("auth_source", pike::ai::ProviderAuthSourceName(st.auth_source));
      w.Field("model_count", st.model_count);
      if (!st.ready && !st.missing_reason.empty()) {
        w.Field("missing_reason", st.missing_reason);
      }
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    const std::string encoded = w.Finish();
    if (encoded.empty()) {
      EmitErr("Error: failed to serialize provider list as JSON");
      return 1;
    }
    EmitOut(encoded);
    return 0;
  }

  std::vector<std::vector<std::string>> ready_rows;
  bool any_inactive = false;
  for (const auto& st : providers) {
    if (!st.ready) {
      any_inactive = true;
      continue;
    }
    if (ready_rows.empty()) {
      ready_rows.push_back(
          {"provider", "status", "protocol", "auth", "models", "endpoint"});
    }
    ready_rows.push_back(
        {st.name, "ready", std::string{ProtocolDisplayName(st)},
         std::string{pike::ai::ProviderAuthSourceName(st.auth_source)},
         st.model_count > 0 ? std::to_string(st.model_count) : std::string{"—"},
         st.base_url});
  }
  if (ready_rows.empty()) {
    EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
  } else {
    for (const auto& line : detail::FormatTableLines(ready_rows)) EmitOut(line);
  }
  if (any_inactive) {
    EmitInactiveProviders(providers, true, ::isatty(STDOUT_FILENO) != 0);
    EmitOut(
        "Hint: run 'pike provider login <name>' for a preset, or "
        "'pike provider add' to configure a custom gateway.");
  }
  return 0;
}

struct WizardAuthResult {
  ProviderAuthMode mode{ProviderAuthMode::kStoredKey};
  std::string api_key{}, api_key_env{};
};

std::optional<int> PromptWizardAuth(bool lb,
                                    const pike::ai::ProviderPreset* preset,
                                    WizardAuthResult& out) {
  auto auth_line = PromptLine(
      lb ? "Auth mode [1] (1=no-auth loopback, 2=save API key in 0600 store, "
           "3=env var): "
         : "Auth mode [1] (1=save API key in 0600 store, 2=env var): ",
      false, kWizardEof);
  if (!auth_line) return 1;
  const std::string_view a = TrimAscii(*auth_line);
  if (lb && (a.empty() || a == "1" || a == "no-auth")) {
    out.mode = ProviderAuthMode::kNoAuth;
    return std::nullopt;
  }
  if ((!lb && a.empty()) || a == (lb ? "2" : "1") || a == "key" ||
      a == "stored") {
    out.mode = ProviderAuthMode::kStoredKey;
    auto key_line = PromptLine("API key (masked): ", true, kWizardEof);
    if (!key_line) return 1;
    out.api_key = std::string{TrimAscii(*key_line)};
    if (out.api_key.empty()) {
      EmitErr("Error: API key must not be empty");
      return 2;
    }
    return std::nullopt;
  }
  if (a == (lb ? "3" : "2") || a == "env") {
    out.mode = ProviderAuthMode::kEnvVar;
    const std::string def_env =
        preset ? std::string{preset->primary_api_key_env} : std::string{};
    auto env_line = PromptLine(
        !def_env.empty()
            ? ("Environment variable name [" + def_env + "]: ")
            : "Environment variable name (e.g. MY_GATEWAY_API_KEY): ",
        false, kWizardEof);
    if (!env_line) return 1;
    out.api_key_env = std::string{TrimAscii(*env_line)};
    if (out.api_key_env.empty()) out.api_key_env = def_env;
    if (auto st = pike::ai::ValidateEnvVarName(out.api_key_env); !st) {
      EmitErr(pike::FormatError(st.error()));
      return 2;
    }
    return std::nullopt;
  }
  EmitErr("Error: invalid auth mode selection '" + std::string{a} + "'");
  return 2;
}

int RunAddWizard() {
  if (!IsStdinTty()) {
    EmitErr(
        "Error: interactive 'pike provider add' requires a TTY. For "
        "non-interactive usage pass:\n"
        "  pike provider add <name> --url <url> [--protocol <proto>] "
        "[--api-key-stdin | --api-key-env <VAR> | --no-auth]");
    return 2;
  }
  auto cli_rt = CliModelRuntime::Open();
  if (!cli_rt) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }

  const auto presets = pike::ai::ProviderPresets();
  EmitOut("Select provider preset or custom gateway:");
  for (std::size_t i = 0; i < presets.size(); ++i) {
    EmitOut(pike::StrCat({"  ", std::to_string(i + 1), ") ", presets[i].name,
                          " (", presets[i].default_base_url, ")"}));
  }
  EmitOut("  " + std::to_string(presets.size() + 1) + ") custom gateway");
  auto choice_line =
      PromptLine("Choice [1-" + std::to_string(presets.size() + 1) +
                     " or provider name]: ",
                 false, kWizardEof);
  if (!choice_line) return 1;

  std::string name;
  const pike::ai::ProviderPreset* preset = nullptr;
  const std::string_view choice = TrimAscii(*choice_line);
  if (const auto idx = ParseOneBasedIndex(choice, presets.size() + 1)) {
    if (*idx <= presets.size()) {
      preset = &presets[*idx - 1];
      name = std::string{preset->name};
    } else {
      auto custom = PromptLine("Custom provider name: ", false, kWizardEof);
      if (!custom) return 1;
      name = std::string{TrimAscii(*custom)};
    }
  } else {
    name = std::string{choice};
    preset = pike::ai::FindProviderPreset(name);
  }
  if (auto st = pike::ai::ValidateProviderName(name); !st) {
    EmitErr(pike::FormatError(st.error()));
    return 2;
  }

  const std::string def_url =
      preset ? std::string{preset->default_base_url} : std::string{};
  auto url_line = PromptLine(
      !def_url.empty() ? ("Endpoint base URL [" + def_url + "]: ")
                       : "Endpoint base URL (e.g. http://127.0.0.1:4000/v1): ",
      false, kWizardEof);
  if (!url_line) return 1;
  std::string raw_url{TrimAscii(*url_line)};
  if (raw_url.empty()) raw_url = def_url;

  bool allow_insecure = false;
  ProviderUrlCheck url_check{};
  if (auto ok_url = pike::ai::ValidateAndNormalizeUrl(raw_url, false)) {
    url_check = std::move(*ok_url);
  } else {
    auto insecure = pike::ai::ValidateAndNormalizeUrl(raw_url, true);
    if (!insecure || !insecure->is_insecure_http) {
      EmitErr(pike::FormatError(ok_url.error()));
      return 2;
    }
    EmitOut("Warning: '" + insecure->normalized_url +
            "' uses unencrypted plaintext http:// over a non-loopback host.");
    if (!PromptYes("Allow insecure plaintext HTTP? [y/N]: ")) {
      EmitErr("Error: aborted insecure HTTP provider setup.");
      return 1;
    }
    allow_insecure = true;
    url_check = std::move(*insecure);
  }

  const ProviderProtocol inferred =
      pike::ai::InferDefaultProtocol(name, url_check.normalized_url);
  constexpr std::array<ProviderProtocol, 4> kProtos = {
      ProviderProtocol::kOpenAiChatCompletions,
      ProviderProtocol::kAnthropicMessages, ProviderProtocol::kOpenAiResponses,
      ProviderProtocol::kGeminiGenerateContent};
  auto proto_line = PromptLine(
      pike::StrCat({"Protocol [", pike::ai::ProviderProtocolName(inferred),
                    "] (1=openai_chat_completions, 2=anthropic_messages, "
                    "3=openai_responses, 4=gemini_generate_content): "}),
      false, kWizardEof);
  if (!proto_line) return 1;
  ProviderProtocol proto = inferred;
  if (const auto p = TrimAscii(*proto_line); !p.empty()) {
    if (const auto idx = ParseOneBasedIndex(p, kProtos.size())) {
      proto = kProtos[*idx - 1];
    } else if (const auto parsed = pike::ai::ParseProviderProtocol(p)) {
      proto = *parsed;
    } else {
      EmitErr("Error: unknown protocol '" + std::string{p} + "'");
      return 2;
    }
  }

  WizardAuthResult auth;
  if (auto rc = PromptWizardAuth(url_check.is_loopback, preset, auth)) {
    return *rc;
  }
  const ProviderAuthMode auth_mode = auth.mode;
  const std::string& api_key = auth.api_key;
  const std::string& api_key_env = auth.api_key_env;

  std::vector<pike::ai::ModelInfo> discovered;
  if (CanProbeAuth((*cli_rt)->Runtime(), auth_mode, api_key_env)) {
    auto probed = RunProbe(
        **cli_rt,
        CandidateProviderTarget{.name = name,
                                .protocol = proto,
                                .base_url = url_check.normalized_url,
                                .api_key_env = api_key_env,
                                .api_key = api_key,
                                .allow_insecure_http = allow_insecure});
    if (!probed) {
      EmitErr(pike::FormatError(probed.error()));
      return 1;
    }
    if (probed->ok) {
      PrintProbeSuccess(*probed);
      discovered = std::move(probed->models);
    } else {
      PrintProbeFailure(name, *probed);
      if (!PromptYes("Save provider configuration anyway? [y/N]: ")) {
        EmitErr("Aborted without saving provider '" + name + "'.");
        return 1;
      }
    }
  }

  std::optional<std::string> default_model;
  const std::size_t shown = std::min<std::size_t>(discovered.size(), 10);
  if (shown > 0) {
    EmitOut("Discovered models (choose default or press Enter to skip):");
    for (std::size_t i = 0; i < shown; ++i) {
      EmitOut("  " + std::to_string(i + 1) + ") " + discovered[i].id);
    }
  }
  if (auto dm_line =
          PromptLine(shown > 0 ? "Default model [Enter to skip]: "
                               : "Default model ID [Enter to skip]: ",
                     false)) {
    if (const auto dm = TrimAscii(*dm_line); !dm.empty()) {
      const auto idx = shown > 0 ? ParseOneBasedIndex(dm, shown) : std::nullopt;
      default_model = idx ? discovered[*idx - 1].id : std::string{dm};
    }
  }

  return SaveAndPrintProvider((*cli_rt)->Runtime(),
                              {.name = name,
                               .base_url = url_check.normalized_url,
                               .protocol = proto,
                               .auth_mode = auth_mode,
                               .api_key = api_key,
                               .api_key_env = api_key_env,
                               .allow_insecure_http = allow_insecure,
                               .default_model = std::move(default_model)});
}

int CmdAdd(std::span<const std::string_view> args) {
  if (args.empty()) return RunAddWizard();
  std::string url;
  std::optional<ProviderProtocol> protocol;
  bool api_key_stdin = false, no_auth = false, allow_insecure = false;
  std::optional<std::string> api_key_env, default_model;
  const std::array<ArgSpec, 8> specs = {{
      RejectPlaintextKeySpec(),
      ArgSpec::Str("--url", &url),
      ArgSpec::ValueCb("--protocol",
                       [&](std::string_view v) -> Status {
                         auto p = pike::ai::ParseProviderProtocol(v);
                         if (!p) {
                           return Fail(
                               ErrorCode::kInvalidArgument,
                               pike::StrCat(
                                   {"Error: unknown protocol '", v,
                                    "'; expected openai_chat_completions, "
                                    "anthropic_messages, openai_responses, or "
                                    "gemini_generate_content"}));
                         }
                         protocol = p;
                         return Ok();
                       }),
      ArgSpec::Flag("--api-key-stdin", &api_key_stdin),
      ArgSpec::Opt("--api-key-env", &api_key_env),
      ArgSpec::Flag("--no-auth", &no_auth),
      ArgSpec::Flag("--allow-insecure-http", &allow_insecure),
      ArgSpec::Opt("--default-model", &default_model),
  }};
  auto parsed = ParseArgs(args, specs);
  if (!parsed) {
    EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  if (parsed->positionals.empty()) {
    EmitErr("Error: pike provider add requires a provider <name>");
    return 2;
  }
  if (parsed->positionals.size() > 1) {
    EmitErr("Error: unexpected positional argument '" + parsed->positionals[1] +
            "'");
    return 2;
  }
  const std::string& name = parsed->positionals[0];
  if (auto st = pike::ai::ValidateProviderName(name); !st) {
    EmitErr(pike::FormatError(st.error()));
    return 2;
  }
  if ((api_key_stdin ? 1 : 0) + (api_key_env ? 1 : 0) + (no_auth ? 1 : 0) > 1) {
    EmitErr(
        "Error: --api-key-stdin, --api-key-env, and --no-auth are mutually "
        "exclusive");
    return 2;
  }
  if (url.empty()) {
    if (const auto* preset = pike::ai::FindProviderPreset(name);
        preset && !preset->default_base_url.empty()) {
      url = std::string{preset->default_base_url};
    } else {
      EmitErr("Error: --url <url> is required for custom provider '" + name +
              "'");
      return 2;
    }
  }
  auto url_check = pike::ai::ValidateAndNormalizeUrl(url, allow_insecure);
  if (!url_check) {
    EmitErr(pike::FormatError(url_check.error()));
    return 2;
  }
  const ProviderProtocol resolved_proto = protocol.value_or(
      pike::ai::InferDefaultProtocol(name, url_check->normalized_url));

  ProviderAuthMode auth_mode = ProviderAuthMode::kNoAuth;
  std::string api_key, resolved_env;
  if (api_key_stdin) {
    auth_mode = ProviderAuthMode::kStoredKey;
    api_key = ReadTrimmedStdin();
    if (api_key.empty()) {
      EmitErr("Error: --api-key-stdin received an empty API key on stdin");
      return 2;
    }
  } else if (api_key_env) {
    auth_mode = ProviderAuthMode::kEnvVar;
    resolved_env = std::string{TrimAscii(*api_key_env)};
    if (auto st = pike::ai::ValidateEnvVarName(resolved_env); !st) {
      EmitErr(pike::FormatError(st.error()));
      return 2;
    }
  } else if (!url_check->is_loopback) {
    EmitErr(no_auth
                ? "Error: --no-auth is only supported for loopback endpoints "
                  "(localhost, 127.0.0.1, [::1]); use --api-key-stdin or "
                  "--api-key-env <VAR> for remote endpoints."
                : ("Error: non-loopback provider '" + name +
                   "' requires --api-key-stdin or --api-key-env <VAR>"));
    return 2;
  }

  auto cli_rt = CliModelRuntime::Open();
  if (!cli_rt) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  if (CanProbeAuth((*cli_rt)->Runtime(), auth_mode, resolved_env)) {
    auto probed = RunProbe(
        **cli_rt,
        CandidateProviderTarget{.name = name,
                                .protocol = resolved_proto,
                                .base_url = url_check->normalized_url,
                                .api_key_env = resolved_env,
                                .api_key = api_key,
                                .allow_insecure_http = allow_insecure});
    if (!probed) {
      EmitErr(pike::FormatError(probed.error()));
      return 1;
    }
    if (!probed->ok) {
      PrintProbeFailure(name, *probed);
      return 1;
    }
    PrintProbeSuccess(*probed);
  } else if (auth_mode == ProviderAuthMode::kEnvVar &&
             !IsEnvVarNonEmpty(resolved_env) &&
             !(*cli_rt)->Runtime().Catalog().IsOffline()) {
    EmitOut("Note: skipped live /models probe because environment variable '" +
            resolved_env + "' is not currently set.");
  }
  return SaveAndPrintProvider((*cli_rt)->Runtime(),
                              {.name = name,
                               .base_url = url_check->normalized_url,
                               .protocol = resolved_proto,
                               .auth_mode = auth_mode,
                               .api_key = api_key,
                               .api_key_env = resolved_env,
                               .allow_insecure_http = allow_insecure,
                               .default_model = default_model});
}

// ---- OAuth Login & Credential-Helper Implementation ----

std::int64_t CurrentUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

pike::Result<pike::HttpResponse> PostHttpSync(
    pike::EventLoop& loop, pike::HttpClient& http, pike::HttpRequest req,
    std::chrono::milliseconds wait_budget = std::chrono::seconds{35}) {
  req.record_trace = false;
  std::optional<pike::Result<pike::HttpResponse>> result;
  constexpr std::size_t kMaxRespBytes = std::size_t{1} << 20;
  PIKE_ASSIGN_OR_RETURN(
      const pike::OpId op,
      http.StartBuffered(std::move(req), kMaxRespBytes,
                         [&](pike::Result<pike::HttpResponse> resp) {
                           result = std::move(resp);
                         }));
  if (!result.has_value()) {
    if (auto wait = loop.RunUntil(op, pike::EventLoop::Now() + wait_budget);
        !wait.has_value()) {
      (void)http.Cancel(op);
      return std::unexpected(std::move(wait.error()));
    }
  }
  if (!result.has_value()) {
    return Fail(ErrorCode::kInternal,
                "OAuth HTTP request completed without a response");
  }
  return std::move(*result);
}

std::string UrlEncode(std::string_view text) {
  constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size() * 3U / 2U);
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                            c == '.' || c == '~';
    if (unreserved) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0FU]);
      out.push_back(kHex[c & 0x0FU]);
    }
  }
  return out;
}

std::string BuildQueryString(
    std::span<const std::pair<std::string_view, std::string_view>> params) {
  std::string out;
  for (const auto& [k, v] : params) {
    if (v.empty()) continue;
    if (!out.empty()) out.push_back('&');
    out += UrlEncode(k);
    out.push_back('=');
    out += UrlEncode(v);
  }
  return out;
}

pike::Result<pike::ai::OAuthCredentialData> ParseTokenEndpointJson(
    std::string_view provider_name, const pike::HttpResponse& resp,
    std::string_view token_endpoint, std::string_view client_id,
    std::string_view default_scope, bool is_subscription) {
  if (resp.http_status < 200 || resp.http_status >= 300) {
    const std::string_view excerpt = TrimAscii(resp.body).substr(0, 256);
    return Fail(ErrorCode::kAuthError,
                "OAuth token exchange failed for '" +
                    std::string{provider_name} + "' (HTTP " +
                    std::to_string(resp.http_status) + ")" +
                    (excerpt.empty() ? std::string{}
                                     : (": " + std::string{excerpt})))
        .WithSysOrHttpCode(resp.http_status);
  }
  const auto doc = pike::json::ParseDoc(resp.body);
  if (!doc || !doc->Root().IsObject()) {
    return Fail(ErrorCode::kParseError,
                "OAuth token exchange returned invalid JSON");
  }
  const auto root = doc->Root();
  const auto access = root.GetString("access_token");
  if (!access || access->empty()) {
    return Fail(ErrorCode::kAuthError,
                "OAuth token response is missing access_token");
  }
  const std::int64_t now = CurrentUnixSeconds();
  std::int64_t expires_at = 0;
  if (const auto exp_in = root.GetInt64("expires_in"); exp_in && *exp_in > 0) {
    expires_at = now + *exp_in;
  } else if (const auto exp_at = root.GetInt64("expires_at");
             exp_at && *exp_at > 0) {
    expires_at = *exp_at;
  }
  return pike::ai::OAuthCredentialData{
      .access_token = std::string{*access},
      .refresh_token =
          std::string{root.GetString("refresh_token").value_or("")},
      .expires_at_unix_sec = expires_at,
      .token_endpoint = std::string{token_endpoint},
      .client_id = std::string{client_id},
      .scope = std::string{root.GetString("scope").value_or(default_scope)},
      .is_subscription = is_subscription,
  };
}

bool DrainNonBlockingStdin(std::string& out) {
  std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
    if (n > 0) {
      out.append(buf.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    return true;
  }
}

using OAuthLoginOptions = pike::ai::OAuthLoginOptions;

int RunOAuthLoginFlow(CliModelRuntime& cli_rt, const std::string& name,
                      const OAuthLoginOptions& opts) {
  pike::ai::OAuthLoginSession session{cli_rt.loop, cli_rt.http};
  const pike::OpId wait_op = cli_rt.loop.CreateOp();
  std::optional<pike::Result<pike::ai::OAuthLoginOutcome>> outcome{};
  bool stdin_registered = false;
  int saved_stdin_flags = -1;
  bool stdin_nonblock_ok = false;
  std::string stdin_buf{};

  auto cleanup_stdin = [&]() {
    if (stdin_registered) {
      (void)cli_rt.loop.RemoveFd(STDIN_FILENO);
      stdin_registered = false;
    }
    if (stdin_nonblock_ok) {
      if (::fcntl(STDIN_FILENO, F_SETFL, saved_stdin_flags) != 0) {
        EmitErr("Warning: failed to restore stdin flags after OAuth wait");
      }
      stdin_nonblock_ok = false;
    }
  };

  auto fail_now = [&](pike::Error err) {
    if (outcome.has_value()) return;
    session.Cancel();
    outcome = std::unexpected(std::move(err));
    cli_rt.loop.Complete(wait_op);
  };

  pike::ai::OAuthLoginCallbacks callbacks{
      .on_authorize_url =
          [&](std::string_view auth_url, std::string_view redirect_uri) {
            EmitOut("Open this URL in your browser to sign in:");
            EmitOut("  " + std::string{auth_url});
            EmitOut("Waiting for OAuth callback on " +
                    std::string{redirect_uri} +
                    " (or paste the redirect URL / code and press Enter)...");
            std::fflush(stdout);

            saved_stdin_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
            stdin_nonblock_ok =
                saved_stdin_flags >= 0 &&
                ::fcntl(STDIN_FILENO, F_SETFL,
                        saved_stdin_flags | O_NONBLOCK) == 0;
            if (stdin_nonblock_ok) {
              if (cli_rt.loop
                      .RegisterFd(
                          STDIN_FILENO, EPOLLIN | EPOLLHUP,
                          [&](std::uint32_t) {
                            const bool eof = DrainNonBlockingStdin(stdin_buf);
                            const std::size_t nl = stdin_buf.find('\n');
                            if (nl == std::string::npos && !eof) return;
                            const std::string line =
                                nl == std::string::npos
                                    ? stdin_buf
                                    : stdin_buf.substr(0, nl);
                            const auto trimmed = TrimAscii(line);
                            if (trimmed.empty()) {
                              if (eof) {
                                (void)cli_rt.loop.RemoveFd(STDIN_FILENO);
                                stdin_registered = false;
                                if (!session.IsLoopbackListening()) {
                                  pike::Status err = Fail(
                                      ErrorCode::kAuthError,
                                      "OAuth login aborted (EOF on stdin)");
                                  fail_now(std::move(err.error()));
                                }
                              }
                              return;
                            }
                            if (auto st = session.SubmitManualInput(trimmed);
                                !st.has_value()) {
                              fail_now(std::move(st.error()));
                            }
                          })
                      .has_value()) {
                stdin_registered = true;
              } else if (!session.IsLoopbackListening()) {
                cleanup_stdin();
                const std::string line = ReadTrimmedStdin();
                if (auto st = session.SubmitManualInput(line); !st.has_value()) {
                  fail_now(std::move(st.error()));
                }
              }
            }
          },
      .on_device_code =
          [](std::string_view verification_uri, std::string_view user_code) {
            EmitOut("Visit: " + std::string{verification_uri});
            EmitOut("Enter code: " + std::string{user_code});
            std::fflush(stdout);
          },
      .on_complete =
          [&](pike::Result<pike::ai::OAuthLoginOutcome> res) {
            if (!outcome.has_value()) outcome = std::move(res);
            cli_rt.loop.Complete(wait_op);
          },
  };

  session.Start(name, opts, std::move(callbacks));
  if (!outcome.has_value()) {
    const auto budget = opts.timeout + std::chrono::seconds{40};
    if (auto waited = cli_rt.loop.RunUntil(wait_op, pike::EventLoop::Now() +
                                                        budget);
        !waited.has_value() && !outcome.has_value()) {
      session.Cancel();
      outcome = std::unexpected(std::move(waited.error()));
    }
  }
  session.Cancel();
  cleanup_stdin();

  if (!outcome.has_value()) {
    EmitErr("Error: OAuth authorization did not complete");
    return 1;
  }
  if (!outcome->has_value()) {
    const auto& err = outcome->error();
    if (err.code == ErrorCode::kInvalidArgument) {
      EmitErr("Error: " + err.message);
      return 2;
    }
    EmitErr(pike::FormatError(err));
    return 1;
  }

  if (outcome->value().oauth.has_value()) {
    auto saved =
        cli_rt.Runtime().Providers().LoginOAuth(name, *outcome->value().oauth);
    if (!saved.has_value()) {
      EmitErr(pike::FormatError(saved.error()));
      return 1;
    }
    EmitOut("Saved OAuth credentials for provider '" + saved->name + "' in " +
            saved->credentials_path + " (mode 0600)");
    return 0;
  }

  auto saved =
      cli_rt.Runtime().Providers().Login(name, outcome->value().api_key);
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved API key for provider '" + saved->name + "' via OAuth in " +
          saved->credentials_path + " (mode 0600)");
  return 0;
}

int CmdLogin(std::span<const std::string_view> args) {
  bool api_key_stdin = false;
  bool use_oauth = false;
  OAuthLoginOptions oauth_opts{};
  std::optional<double> timeout_sec;
  const std::array<ArgSpec, 12> specs = {{
      RejectPlaintextKeySpec(),
      ArgSpec::Flag("--api-key-stdin", &api_key_stdin),
      ArgSpec::Flag("--oauth", &use_oauth),
      ArgSpec::Flag("--no-browser", &oauth_opts.no_browser),
      ArgSpec::Flag("--device-code", &oauth_opts.device_code),
      ArgSpec::Opt("--redirect-url", &oauth_opts.redirect_url),
      ArgSpec::Opt("--oauth-authorize-url", &oauth_opts.authorize_url),
      ArgSpec::Opt("--oauth-token-url", &oauth_opts.token_url),
      ArgSpec::Opt("--oauth-device-code-url", &oauth_opts.device_code_url),
      ArgSpec::Opt("--oauth-client-id", &oauth_opts.client_id),
      ArgSpec::Opt("--oauth-scope", &oauth_opts.scope),
      ArgSpec::ValueCb("--oauth-callback-port",
                       [&](std::string_view v) -> Status {
                         const auto p =
                             detail::ParseUnsignedInt<std::uint16_t>(v);
                         if (!p.has_value()) {
                           return Fail(
                               ErrorCode::kInvalidArgument,
                               "Error: --oauth-callback-port must be 0..65535");
                         }
                         oauth_opts.callback_port = p;
                         return Ok();
                       }),
  }};
  std::vector<ArgSpec> all_specs(specs.begin(), specs.end());
  all_specs.push_back(
      ArgSpec::ValueCb("--timeout", [&](std::string_view v) -> Status {
        const auto s = detail::ParsePositiveSeconds(v);
        if (!s.has_value()) {
          return Fail(ErrorCode::kInvalidArgument,
                      "Error: --timeout must be a positive number of seconds");
        }
        timeout_sec = s;
        return Ok();
      }));

  auto parsed = ParseArgs(args, all_specs);
  if (!parsed) {
    EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  if (parsed->positionals.empty()) {
    EmitErr("Error: pike provider login requires a provider <name>");
    return 2;
  }
  if (parsed->positionals.size() > 1) {
    EmitErr("Error: unexpected argument '" + parsed->positionals[1] + "'");
    return 2;
  }
  if (use_oauth && api_key_stdin) {
    EmitErr("Error: --oauth and --api-key-stdin are mutually exclusive");
    return 2;
  }
  if (timeout_sec.has_value()) {
    oauth_opts.timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*timeout_sec * 1000)};
  }
  const std::string& name = parsed->positionals[0];
  if (auto st = pike::ai::ValidateProviderName(name); !st) {
    EmitErr(pike::FormatError(st.error()));
    return 1;
  }
  auto cli_rt = CliModelRuntime::Open();
  if (!cli_rt) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }

  if (use_oauth) {
    if (name != "github-copilot") {
      const auto existing = (*cli_rt)->Runtime().Catalog().FindProvider(name);
      if (!existing) {
        const Status err =
            Fail(ErrorCode::kNotFound, "Unknown provider '" + name +
                                           "'. Run 'pike provider add " + name +
                                           " --url <url>' first.");
        EmitErr(pike::FormatError(err.error()));
        return 1;
      }
      if (!existing->protocol) {
        const Status err = Fail(ErrorCode::kInvalidArgument,
                                "Invalid protocol '" + existing->protocol_name +
                                    "' configured for provider '" + name + "'");
        EmitErr(pike::FormatError(err.error()));
        return 1;
      }
    }
    return RunOAuthLoginFlow(**cli_rt, name, oauth_opts);
  }

  const auto existing = (*cli_rt)->Runtime().Catalog().FindProvider(name);
  if (!existing) {
    const Status err =
        Fail(ErrorCode::kNotFound, "Unknown provider '" + name +
                                       "'. Run 'pike provider add " + name +
                                       " --url <url>' first.");
    EmitErr(pike::FormatError(err.error()));
    return 1;
  }
  if (!existing->protocol) {
    const Status err = Fail(ErrorCode::kInvalidArgument,
                            "Invalid protocol '" + existing->protocol_name +
                                "' configured for provider '" + name + "'");
    EmitErr(pike::FormatError(err.error()));
    return 1;
  }
  std::string api_key;
  if (api_key_stdin || !IsStdinTty()) {
    api_key = ReadTrimmedStdin();
  } else {
    auto line = PromptLine("API key for " + name + " (masked): ", true,
                           "Error: aborted login (EOF)");
    if (!line) return 1;
    api_key = std::string{TrimAscii(*line)};
  }
  if (api_key.empty()) {
    EmitErr("Error: API key must not be empty");
    return 2;
  }
  auto saved = (*cli_rt)->Runtime().Providers().Login(name, api_key);
  if (!saved) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved API key for provider '" + saved->name + "'" +
          (saved->credentials_path.empty()
               ? std::string{}
               : (" in " + saved->credentials_path + " (mode 0600)")));
  return 0;
}

int CmdPrintApiKey(std::span<const std::string_view> args) {
  std::string name;
  std::unique_ptr<CliModelRuntime> cli_rt;
  if (auto rc =
          OpenNamedProvider(args, "print-api-key", nullptr, name, cli_rt)) {
    return *rc;
  }
  auto key = RunTaskSync(cli_rt->loop,
                         cli_rt->Runtime().Providers().ResolveApiKey(name),
                         std::chrono::seconds{15});
  if (!key.has_value()) {
    EmitErr(pike::FormatError(key.error()));
    return 1;
  }
  EmitOut(*key);
  return 0;
}

int CmdPrintBearerToken(std::span<const std::string_view> args) {
  std::int64_t min_expiry_sec = 300;
  const std::array<ArgSpec, 1> specs = {{
      ArgSpec::ValueCb(
          "--min-expiry",
          [&](std::string_view v) -> Status {
            const auto sec = detail::ParseUnsignedInt<std::int64_t>(v);
            if (!sec.has_value()) {
              return Fail(ErrorCode::kInvalidArgument,
                          "Error: --min-expiry must be a non-negative integer "
                          "(seconds)");
            }
            min_expiry_sec = *sec;
            return Ok();
          }),
  }};
  auto parsed = ParseArgs(args, specs);
  if (!parsed) {
    EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  if (parsed->positionals.empty()) {
    EmitErr(
        "Error: pike provider print-bearer-token requires a provider <name>");
    return 2;
  }
  if (parsed->positionals.size() > 1) {
    EmitErr("Error: unexpected argument '" + parsed->positionals[1] + "'");
    return 2;
  }
  const std::string& name = parsed->positionals[0];
  if (auto st = pike::ai::ValidateProviderName(name); !st) {
    EmitErr(pike::FormatError(st.error()));
    return 1;
  }
  auto data_dir = pike::config::ResolveDataDir();
  if (!data_dir.has_value()) {
    EmitErr(pike::FormatError(data_dir.error()));
    return 1;
  }
  const pike::config::ProviderCredentialStore store{*data_dir};
  auto cur = store.Get(name);
  if (!cur.has_value()) {
    EmitErr(pike::FormatError(cur.error()));
    return 1;
  }
  const auto& cred_opt = *cur;
  if (!cred_opt.has_value() || !cred_opt->IsOAuth() ||
      cred_opt->access_token.empty()) {
    EmitErr("Error: provider '" + name +
            "' is not configured with an OAuth bearer token");
    return 1;
  }
  const std::int64_t now = CurrentUnixSeconds();
  if (!cred_opt->NeedsRefresh(now, min_expiry_sec)) {
    EmitOut(cred_opt->access_token);
    return 0;
  }

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  auto refreshed = store.RefreshWithLock(
      name, now, min_expiry_sec,
      [&](const pike::config::ProviderCredential& current)
          -> pike::Result<pike::config::ProviderCredential> {
        const std::string lower_ep = ToLowerAscii(current.token_endpoint);
        const bool use_json =
            name == "anthropic" ||
            lower_ep.find("claude.com") != std::string::npos ||
            lower_ep.find("anthropic.com") != std::string::npos;
        pike::HttpRequest req;
        req.method = "POST";
        req.url = current.token_endpoint;
        req.headers.push_back({"accept", "application/json"});
        if (use_json) {
          req.headers.push_back({"content-type", "application/json"});
          pike::json::Writer w;
          w.BeginObject();
          w.Field("grant_type", "refresh_token");
          w.Field("refresh_token", current.refresh_token);
          if (!current.client_id.empty()) {
            w.Field("client_id", current.client_id);
          }
          w.EndObject();
          req.body = w.Finish();
        } else {
          req.headers.push_back(
              {"content-type", "application/x-www-form-urlencoded"});
          const std::array<std::pair<std::string_view, std::string_view>, 3>
              form = {{{"grant_type", "refresh_token"},
                       {"refresh_token", current.refresh_token},
                       {"client_id", current.client_id}}};
          req.body = BuildQueryString(form);
        }
        PIKE_ASSIGN_OR_RETURN(const auto resp,
                              PostHttpSync(loop, http, std::move(req)));
        PIKE_ASSIGN_OR_RETURN(
            const auto next_data,
            ParseTokenEndpointJson(name, resp, current.token_endpoint,
                                   current.client_id, current.scope,
                                   current.is_subscription));
        pike::config::ProviderCredential next = current;
        next.auth_type = "oauth";
        next.access_token = next_data.access_token;
        if (!next_data.refresh_token.empty()) {
          next.refresh_token = next_data.refresh_token;
        }
        if (next_data.expires_at_unix_sec > 0) {
          next.expires_at_unix_sec = next_data.expires_at_unix_sec;
        }
        if (!next_data.scope.empty()) next.scope = next_data.scope;
        return next;
      });
  if (!refreshed.has_value()) {
    EmitErr(pike::FormatError(refreshed.error()));
    return 1;
  }
  EmitOut(refreshed->access_token);
  return 0;
}

int CmdLogout(std::span<const std::string_view> args) {
  std::string name;
  std::unique_ptr<CliModelRuntime> cli_rt;
  if (auto rc = OpenNamedProvider(args, "logout", nullptr, name, cli_rt)) {
    return *rc;
  }
  auto removed = cli_rt->Runtime().Providers().Logout(name);
  if (!removed) {
    EmitErr(pike::FormatError(removed.error()));
    return 1;
  }
  EmitOut((*removed ? "Removed stored API key for provider '"
                    : "No stored API key found for provider '") +
          name + "'.");
  return 0;
}

int CmdRemove(std::span<const std::string_view> args) {
  std::string name;
  std::unique_ptr<CliModelRuntime> cli_rt;
  if (auto rc = OpenNamedProvider(args, "remove", nullptr, name, cli_rt)) {
    return *rc;
  }
  auto removed = cli_rt->Runtime().Providers().Remove(name);
  if (!removed) {
    EmitErr(pike::FormatError(removed.error()));
    return 1;
  }
  if (!removed->removed_config && !removed->removed_credential) {
    EmitErr("Error: provider '" + name +
            "' has no saved configuration or stored credentials.");
    return 1;
  }
  const std::string_view what =
      (removed->removed_config && removed->removed_credential)
          ? " (config entry and stored API key)"
          : (removed->removed_config ? " (config entry)" : " (stored API key)");
  EmitOut(pike::StrCat(
      {"Removed provider '", name, "'", what,
       removed->is_preset
           ? "; built-in preset remains available as an inactive template."
           : "."}));
  return 0;
}

int CmdTest(std::span<const std::string_view> args) {
  std::string name;
  std::unique_ptr<CliModelRuntime> cli_rt;
  if (auto rc = OpenNamedProvider(args, "test", nullptr, name, cli_rt)) {
    return *rc;
  }
  auto probed = RunProbe(
      *cli_rt, SavedProviderTarget{.name = name, .allow_insecure_http = true});
  if (!probed) {
    EmitErr(pike::FormatError(probed.error()));
    return 1;
  }
  if (!probed->ok) {
    PrintProbeFailure(name, *probed);
    return 1;
  }
  EmitOut("Provider '" + probed->provider + "' OK");
  EmitOut("  endpoint: " + probed->endpoint_url);
  EmitOut("  http_status: " + std::to_string(probed->http_status));
  EmitOut("  latency: " + std::to_string(probed->latency_ms) + "ms");
  EmitOut("  models: " + std::to_string(probed->model_count));
  if (!probed->sample_model_ids.empty()) {
    EmitOut("  samples: " + JoinStrings(probed->sample_model_ids, ", "));
  }
  if (!probed->cache_warning.empty()) {
    EmitErr("Warning: " + probed->cache_warning);
  }
  return 0;
}

}  // namespace provider_cmd

int RunProviderCommand(std::span<const std::string_view> args) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    provider_cmd::EmitOut(provider_cmd::kHelpText);
    return 0;
  }
  using Handler = int (*)(std::span<const std::string_view>);
  constexpr std::array<std::pair<std::string_view, Handler>, 8> kSubs = {{
      {"list", provider_cmd::CmdList},
      {"add", provider_cmd::CmdAdd},
      {"login", provider_cmd::CmdLogin},
      {"logout", provider_cmd::CmdLogout},
      {"remove", provider_cmd::CmdRemove},
      {"test", provider_cmd::CmdTest},
      {"print-api-key", provider_cmd::CmdPrintApiKey},
      {"print-bearer-token", provider_cmd::CmdPrintBearerToken},
  }};
  for (const auto& [name, fn] : kSubs) {
    if (args[0] == name) return fn(args.subspan(1));
  }
  provider_cmd::EmitErr(
      "Error: unknown 'pike provider' subcommand '" + std::string{args[0]} +
      "'. Expected list, add, remove, login, logout, test, print-api-key, or "
      "print-bearer-token.");
  return 2;
}

// ---- `pike --list-models` ----

int RunListModels(const ListModelsOptions& options) {
  pike::ai::OpenOptions open_opts{
      .offline = options.offline,
      .allow_env_mock = true,
  };
  if (const char* env_ws = std::getenv("PIKE_WORKSPACE");
      env_ws != nullptr && env_ws[0] != '\0') {
    open_opts.cwd = env_ws;
  }
  auto cli_rt = provider_cmd::CliModelRuntime::Open(std::move(open_opts));
  if (!cli_rt) {
    detail::EmitErr(pike::FormatError(cli_rt.error()));
    return 2;
  }

  auto& runtime = (*cli_rt)->Runtime();
  std::string provider_filter;
  if (!runtime.Inference().IsMock()) {
    if (const char* penv = std::getenv("PIKE_PROVIDER");
        penv != nullptr && *penv != '\0' && std::string_view{penv} != "mock") {
      provider_filter = penv;
    }
  }

  std::vector<std::string> warnings = runtime.Catalog().Diagnostics();
  if (!runtime.Inference().IsMock() && !runtime.Catalog().IsOffline()) {
    auto refreshed = provider_cmd::RunTaskSync(
        (*cli_rt)->loop,
        runtime.Catalog().Refresh({.provider = provider_filter,
                                   .force_refresh = options.refresh,
                                   .save_cache = true}),
        std::chrono::seconds{15});
    if (!refreshed) {
      warnings.push_back(
          refreshed.error().code == pike::ErrorCode::kTimeout
              ? "Timed out refreshing remote /models catalog; falling back to "
                "cached/declared models"
              : "Failed refreshing remote /models catalog: " +
                    refreshed.error().message +
                    "; falling back to cached/declared models");
    } else {
      const auto current = runtime.Catalog().AvailableModels();
      for (const auto& pr : refreshed->providers) {
        if (pr.outcome != pike::ai::ProviderRefreshOutcome::kFailed) continue;
        const bool has_fb = std::ranges::any_of(
            current, [&](const auto& m) { return m.provider == pr.provider; });
        warnings.push_back("Failed refreshing models from '" + pr.provider +
                           "': " + pr.error_message +
                           (has_fb ? " (using cached/declared catalog)" : ""));
      }
      if (!refreshed->cache_save_error.empty()) {
        warnings.push_back("Could not save model catalog cache: " +
                           refreshed->cache_save_error);
      }
    }
  }
  for (const auto& w : warnings) detail::EmitErr("Warning: " + w);

  auto filter_chat = [&](std::vector<pike::ai::ModelInfo> raw) {
    std::erase_if(raw, [&](const auto& m) {
      return m.kind != pike::ai::ModelKind::kChat ||
             (!provider_filter.empty() && m.provider != provider_filter);
    });
    return raw;
  };

  const bool mock_fb = runtime.Inference().IsMock() &&
                       runtime.Catalog().AvailableModels().empty();
  auto models = filter_chat(runtime.Catalog().AvailableModels());
  if (mock_fb) {
    models.push_back({.id = "mock",
                      .name = "Mock Model",
                      .provider = "mock",
                      .kind = pike::ai::ModelKind::kChat,
                      .input_modalities = {pike::ai::InputModality::kText,
                                           pike::ai::InputModality::kImage},
                      .reasoning_levels = pike::ai::ThinkingLevelsUpTo(
                          pike::ai::ThinkingLevel::kMax),
                      .context_window = 200000,
                      .max_output_tokens = 16384});
  }

  auto statuses = runtime.Catalog().ProviderStatuses();
  if (!provider_filter.empty()) {
    std::erase_if(statuses,
                  [&](const auto& st) { return st.name != provider_filter; });
  }

  const bool dim_ansi = ::isatty(STDOUT_FILENO) != 0;
  auto finish = [&]() {
    if (options.all)
      provider_cmd::EmitInactiveProviders(statuses, false, dim_ansi);
    std::fflush(stdout);
    return 0;
  };

  const bool any_ready =
      runtime.Inference().IsMock() ||
      std::ranges::any_of(statuses, &pike::ai::ProviderStatus::ready);
  if (!any_ready && models.empty()) {
    detail::EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
    return finish();
  }
  if (models.empty()) {
    detail::EmitOut(
        "No cached or declared models available. Run 'pike --list-models "
        "--refresh' online or declare models in config.json.");
    return finish();
  }
  if (options.search_pattern && !options.search_pattern->empty()) {
    models = mock_fb
                 ? pike::ai::FuzzyFilterModels(models, *options.search_pattern)
                 : filter_chat(
                       runtime.Catalog().FilterModels(*options.search_pattern));
    if (models.empty()) {
      detail::EmitOut(pike::StrCat(
          {"No models matching \"", *options.search_pattern, "\""}));
      return finish();
    }
  }

  std::ranges::sort(models, [](const auto& a, const auto& b) {
    return a.provider != b.provider ? a.provider < b.provider : a.id < b.id;
  });

  std::vector<std::vector<std::string>> rows;
  rows.reserve(models.size() + 1);
  rows.push_back({"provider", "model", "context", "max-out", "thinking",
                  "images", "source"});
  for (const auto& m : models) {
    rows.push_back(
        {m.provider.empty() ? std::string{"custom"} : m.provider, m.id,
         pike::ai::FormatTokenCount(m.context_window),
         pike::ai::FormatTokenCount(m.max_output_tokens),
         m.SupportsReasoning() ? "yes" : "no",
         m.SupportsImageInput() ? "yes" : "no",
         std::string{pike::ai::MetadataProvenanceName(m.provenance)}});
  }
  for (const auto& line : detail::FormatTableLines(rows, {}, true)) {
    detail::EmitOut(line);
  }
  return finish();
}

}  // namespace pike::cli
