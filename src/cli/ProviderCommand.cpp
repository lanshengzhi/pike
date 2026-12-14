#include "pike/cli/ListModelsCommand.hpp"
#include "pike/cli/ProviderCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/UniqueFd.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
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

std::string ReadEnvOrEmpty(const char* name) {
  const char* v =
      (name != nullptr && *name != '\0') ? std::getenv(name) : nullptr;
  return (v != nullptr && *v != '\0') ? std::string{v} : std::string{};
}

bool EnvTruthy(const char* name) {
  const std::string l = ToLowerAscii(TrimAscii(ReadEnvOrEmpty(name)));
  return l == "1" || l == "true" || l == "yes" || l == "on";
}

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = pike::Base64Encode(bytes);
  for (char& c : out) {
    if (c == '+')
      c = '-';
    else if (c == '/')
      c = '_';
  }
  while (!out.empty() && out.back() == '=') out.pop_back();
  return out;
}

pike::Result<std::string> GenerateRandomBase64Url(std::size_t num_bytes) {
  std::vector<std::uint8_t> buf(num_bytes);
  std::size_t filled = 0;
  while (filled < buf.size()) {
    const ssize_t n = ::getrandom(buf.data() + filled, buf.size() - filled, 0U);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    pike::UniqueFd urand{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
    if (!urand.Valid()) {
      return Fail(ErrorCode::kIoError,
                  "failed to read random bytes for OAuth PKCE");
    }
    while (filled < buf.size()) {
      const ssize_t r =
          ::read(urand.Get(), buf.data() + filled, buf.size() - filled);
      if (r > 0) {
        filled += static_cast<std::size_t>(r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        return Fail(ErrorCode::kIoError,
                    "failed to read /dev/urandom for OAuth PKCE");
      }
    }
  }
  return Base64UrlEncode(buf);
}

struct PkcePair {
  std::string verifier{};
  std::string challenge{};
};

pike::Result<PkcePair> GeneratePkcePair() {
  PIKE_ASSIGN_OR_RETURN(std::string verifier, GenerateRandomBase64Url(32));
  const auto digest = pike::Sha256Digest(verifier);
  return PkcePair{.verifier = std::move(verifier),
                  .challenge = Base64UrlEncode(digest)};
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

int HexVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::string UrlDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '+') {
      out.push_back(' ');
    } else if (text[i] == '%' && i + 2 < text.size()) {
      const int hi = HexVal(text[i + 1]);
      const int lo = HexVal(text[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      } else {
        out.push_back(text[i]);
      }
    } else {
      out.push_back(text[i]);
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

std::map<std::string, std::string> ParseQueryParams(std::string_view query) {
  std::map<std::string, std::string> out;
  for (std::size_t pos = 0; pos <= query.size();) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair = amp == std::string_view::npos
                                      ? query.substr(pos)
                                      : query.substr(pos, amp - pos);
    if (!pair.empty()) {
      const std::size_t eq = pair.find('=');
      if (eq == std::string_view::npos) {
        out.emplace(UrlDecode(pair), std::string{});
      } else {
        out.insert_or_assign(UrlDecode(pair.substr(0, eq)),
                             UrlDecode(pair.substr(eq + 1)));
      }
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
  return out;
}

struct ParsedAuthInput {
  std::string code{};
  std::string state{};
  std::string error{};
  std::string error_description{};
};

ParsedAuthInput ParseAuthorizationInput(std::string_view raw) {
  const std::string_view val = TrimAscii(raw);
  if (val.empty()) return {};
  if (val.starts_with("http://") || val.starts_with("https://")) {
    const std::size_t q = val.find('?');
    if (q != std::string_view::npos) {
      const std::size_t frag = val.find('#', q + 1);
      const std::string_view query = frag == std::string_view::npos
                                         ? val.substr(q + 1)
                                         : val.substr(q + 1, frag - (q + 1));
      auto params = ParseQueryParams(query);
      return {.code = params["code"],
              .state = params["state"],
              .error = params["error"],
              .error_description = params["error_description"]};
    }
    return {};
  }
  if (const std::size_t hash = val.find('#'); hash != std::string_view::npos) {
    return {.code = std::string{val.substr(0, hash)},
            .state = std::string{val.substr(hash + 1)}};
  }
  if (val.find("code=") != std::string_view::npos) {
    auto params = ParseQueryParams(val);
    return {.code = params["code"],
            .state = params["state"],
            .error = params["error"],
            .error_description = params["error_description"]};
  }
  return {.code = std::string{val}};
}

std::string ExtractOpenAiAccountIdFromJwt(std::string_view jwt) {
  const std::size_t p1 = jwt.find('.');
  if (p1 == std::string_view::npos) return {};
  const std::size_t p2 = jwt.find('.', p1 + 1);
  if (p2 == std::string_view::npos) return {};
  std::string payload{jwt.substr(p1 + 1, p2 - p1 - 1)};
  for (char& c : payload) {
    if (c == '-')
      c = '+';
    else if (c == '_')
      c = '/';
  }
  while (payload.size() % 4U != 0U) payload.push_back('=');
  auto decoded = pike::Base64Decode(payload);
  if (!decoded.has_value()) return {};
  auto doc = pike::json::ParseDoc(*decoded);
  if (!doc || !doc->Root().IsObject()) return {};
  const auto auth = doc->Root().Find("https://api.openai.com/auth");
  if (!auth.IsObject()) return {};
  if (const auto id = auth.GetString("chatgpt_account_id");
      id && !id->empty()) {
    return std::string{*id};
  }
  return {};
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

void SleepOnLoopSync(pike::EventLoop& loop, std::chrono::milliseconds delay) {
  if (delay.count() <= 0) return;
  const pike::OpId op = loop.CreateOp();
  pike::ScopedLoopTimer timer;
  timer.ScheduleAfter(loop, delay, [&loop, op]() { loop.Complete(op); });
  (void)loop.RunUntil(op,
                      pike::EventLoop::Now() + delay + std::chrono::seconds{2});
}

void TryOpenBrowser(pike::EventLoop& loop, std::string_view url) {
  if (ReadEnvOrEmpty("DISPLAY").empty() &&
      ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
    return;
  }
  pike::ProcDriver procs{loop};
  const std::vector<std::string> argv = {"xdg-open", std::string{url}};
  auto spawned = procs.Spawn(
      argv,
      {.max_output_bytes = 4096U,
       .retain_output = false,
       .deadline = pike::EventLoop::Now() + std::chrono::seconds{2}},
      {}, {});
  if (spawned.has_value()) {
    (void)loop.RunUntil(
        *spawned, pike::EventLoop::Now() + std::chrono::milliseconds{250});
  }
}

struct LoopbackBindResult {
  pike::UniqueFd fd{};
  std::uint16_t port{0};
};

pike::Result<LoopbackBindResult> BindLoopbackListener(
    std::string_view host, std::uint16_t preferred_port) {
  auto try_bind = [&](std::uint16_t port) -> pike::Result<LoopbackBindResult> {
    pike::UniqueFd fd{
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd.Valid()) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to create OAuth loopback socket: "} +
                      std::strerror(errno));
    }
    int one = 1;
    (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    const std::string bind_host = (host.empty() || host == "localhost")
                                      ? std::string{"127.0.0.1"}
                                      : std::string{host};
    if (::inet_pton(AF_INET, bind_host.c_str(), &addr.sin_addr) != 1) {
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    if (::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to bind OAuth loopback listener: "} +
                      std::strerror(errno));
    }
    if (::listen(fd.Get(), 8) != 0) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to listen on OAuth loopback socket: "} +
                      std::strerror(errno));
    }
    sockaddr_in actual{};
    socklen_t len = sizeof(actual);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&actual), &len) !=
        0) {
      return Fail(ErrorCode::kIoError, "failed to inspect OAuth loopback port");
    }
    return LoopbackBindResult{.fd = std::move(fd),
                              .port = ntohs(actual.sin_port)};
  };

  auto bound = try_bind(preferred_port);
  if (!bound.has_value() && preferred_port != 0) {
    bound = try_bind(0);
  }
  return bound;
}

void SendHttpResponse(int client_fd, int status, std::string_view status_text,
                      std::string_view html_body) {
  const std::string resp = pike::StrCat(
      {"HTTP/1.1 ", std::to_string(status), " ", status_text,
       "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: ",
       std::to_string(html_body.size()), "\r\nConnection: close\r\n\r\n",
       html_body});
  std::size_t off = 0;
  while (off < resp.size()) {
    const ssize_t n =
        ::send(client_fd, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
}

struct LoopbackWaitParams {
  std::string_view callback_host{"127.0.0.1"};
  std::string_view redirect_host{"localhost"};
  std::uint16_t preferred_port{0};
  std::string callback_path{"/callback"};
  std::string expected_state{};
  bool no_browser{false};
  std::chrono::milliseconds timeout{std::chrono::seconds{300}};
  std::function<std::string(std::string_view redirect_uri)>
      build_authorize_url{};
};

struct LoopbackWaitOutcome {
  std::string code{};
  std::string state{};
  std::string redirect_uri{};
};

bool DrainNonBlockingFd(int fd, std::string& out, bool is_socket,
                        std::size_t max_bytes) {
  std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = is_socket ? ::recv(fd, buf.data(), buf.size(), 0)
                                : ::read(fd, buf.data(), buf.size());
    if (n > 0) {
      out.append(buf.data(), static_cast<std::size_t>(n));
      if (max_bytes > 0 && out.size() > max_bytes) return false;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    return true;
  }
}

std::optional<pike::Result<LoopbackWaitOutcome>> HandleOAuthCallbackHttpRequest(
    int cfd, std::string_view raw_req, const LoopbackWaitParams& params,
    std::string_view redirect_uri) {
  constexpr std::string_view kOkHtml =
      "<!doctype html><html><body><h1>Authorization complete</h1>"
      "<p>You can close this window and return to pike.</p></body></html>";
  constexpr std::string_view kErrHtml =
      "<!doctype html><html><body><h1>Authorization failed</h1>"
      "<p>You can close this window and return to pike.</p></body></html>";
  constexpr std::string_view kNotFoundHtml =
      "<!doctype html><html><body><p>Not found.</p></body></html>";

  const std::size_t line_end = raw_req.find("\r\n");
  const std::string_view line = line_end == std::string_view::npos
                                    ? raw_req
                                    : raw_req.substr(0, line_end);
  const std::size_t sp1 = line.find(' ');
  const std::size_t sp2 = sp1 == std::string_view::npos
                              ? std::string_view::npos
                              : line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return std::nullopt;
  }
  const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::size_t q = target.find('?');
  const std::string_view path =
      q == std::string_view::npos ? target : target.substr(0, q);
  if (path != params.callback_path) {
    SendHttpResponse(cfd, 404, "Not Found", kNotFoundHtml);
    return std::nullopt;
  }
  const std::string_view query =
      q == std::string_view::npos ? std::string_view{} : target.substr(q + 1);
  auto qparams = ParseQueryParams(query);
  if (!qparams["error"].empty()) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    const std::string detail =
        qparams["error_description"].empty()
            ? qparams["error"]
            : (qparams["error"] + ": " + qparams["error_description"]);
    return Fail(ErrorCode::kAuthError, "OAuth authorization failed: " + detail);
  }
  if (!params.expected_state.empty() &&
      qparams["state"] != params.expected_state) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return Fail(ErrorCode::kAuthError, "OAuth state mismatch on callback");
  }
  if (qparams["code"].empty()) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return Fail(ErrorCode::kAuthError,
                "OAuth callback missing authorization code");
  }
  SendHttpResponse(cfd, 200, "OK", kOkHtml);
  return LoopbackWaitOutcome{.code = qparams["code"],
                             .state = qparams["state"].empty()
                                          ? params.expected_state
                                          : qparams["state"],
                             .redirect_uri = std::string(redirect_uri)};
}

pike::Result<LoopbackWaitOutcome> ParseOAuthStdinLine(
    std::string_view trimmed, std::string_view expected_state,
    std::string_view redirect_uri) {
  const auto parsed = ParseAuthorizationInput(trimmed);
  if (!parsed.error.empty()) {
    return Fail(ErrorCode::kAuthError,
                "OAuth authorization failed: " + parsed.error);
  }
  if (!expected_state.empty() && !parsed.state.empty() &&
      parsed.state != expected_state) {
    return Fail(ErrorCode::kAuthError, "OAuth state mismatch");
  }
  if (parsed.code.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Missing authorization code in pasted input");
  }
  return LoopbackWaitOutcome{.code = parsed.code,
                             .state = parsed.state.empty()
                                          ? std::string(expected_state)
                                          : parsed.state,
                             .redirect_uri = std::string(redirect_uri)};
}

struct OAuthLoopbackWaiter {
  pike::EventLoop& loop;
  const LoopbackWaitParams& params;
  std::string redirect_uri{};
  pike::OpId wait_op{0};
  pike::UniqueFd listen_fd{};
  std::optional<pike::Result<LoopbackWaitOutcome>> outcome{};
  std::vector<pike::UniqueFd> client_fds{};
  std::map<int, std::string> client_bufs{};
  bool stdin_registered{false};
  std::string stdin_buf{};

  void Finish(pike::Result<LoopbackWaitOutcome> res) {
    if (outcome.has_value()) return;
    outcome = std::move(res);
    loop.Complete(wait_op);
  }

  void CleanupFds() {
    if (stdin_registered) {
      (void)loop.RemoveFd(STDIN_FILENO);
      stdin_registered = false;
    }
    if (listen_fd.Valid()) {
      (void)loop.RemoveFd(listen_fd.Get());
      (void)listen_fd.Close();
    }
    for (auto& cfd : client_fds) {
      if (cfd.Valid()) {
        (void)loop.RemoveFd(cfd.Get());
        (void)cfd.Close();
      }
    }
    client_fds.clear();
    client_bufs.clear();
  }

  void OnClientReadable(int raw_cfd) {
    const bool eof =
        DrainNonBlockingFd(raw_cfd, client_bufs[raw_cfd], true, 32768U);
    const std::string& req = client_bufs[raw_cfd];
    if (req.find("\r\n\r\n") == std::string::npos &&
        req.find("\n\n") == std::string::npos && !eof) {
      return;
    }
    if (auto res =
            HandleOAuthCallbackHttpRequest(raw_cfd, req, params, redirect_uri);
        res.has_value()) {
      Finish(std::move(*res));
    }
    (void)loop.RemoveFd(raw_cfd);
    client_bufs.erase(raw_cfd);
    for (auto& slot : client_fds) {
      if (slot.Get() == raw_cfd) (void)slot.Close();
    }
  }

  void AcceptClients(int lfd) {
    while (true) {
      pike::UniqueFd cfd{
          ::accept4(lfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
      if (!cfd.Valid()) break;
      const int raw_cfd = cfd.Get();
      client_fds.push_back(std::move(cfd));
      if (!loop.RegisterFd(
              raw_cfd, EPOLLIN | EPOLLRDHUP | EPOLLHUP,
              [this, raw_cfd](std::uint32_t) { OnClientReadable(raw_cfd); })) {
        client_fds.pop_back();
      }
    }
  }

  void OnStdinReadable() {
    const bool eof = DrainNonBlockingFd(STDIN_FILENO, stdin_buf, false, 0);
    const std::size_t nl = stdin_buf.find('\n');
    if (nl == std::string::npos && !eof) return;
    const std::string line =
        nl == std::string::npos ? stdin_buf : stdin_buf.substr(0, nl);
    const auto trimmed = TrimAscii(line);
    if (trimmed.empty()) {
      if (eof) {
        (void)loop.RemoveFd(STDIN_FILENO);
        stdin_registered = false;
        if (!listen_fd.Valid()) {
          Finish(Fail(ErrorCode::kAuthError,
                      "OAuth login aborted (EOF on stdin)"));
        }
      }
      return;
    }
    Finish(ParseOAuthStdinLine(trimmed, params.expected_state, redirect_uri));
  }
};

pike::Result<LoopbackWaitOutcome> ReadFallbackOAuthStdin(
    int saved_stdin_flags, std::string_view expected_state,
    std::string_view redirect_uri) {
  if (::fcntl(STDIN_FILENO, F_SETFL, saved_stdin_flags) != 0) {
    return Fail(ErrorCode::kIoError, "failed to restore stdin flags");
  }
  const auto parsed = ParseAuthorizationInput(ReadTrimmedStdin());
  if (parsed.code.empty()) {
    return Fail(ErrorCode::kAuthError,
                "OAuth login failed: unable to bind loopback listener and "
                "no authorization code provided on stdin");
  }
  return LoopbackWaitOutcome{.code = parsed.code,
                             .state = parsed.state.empty()
                                          ? std::string(expected_state)
                                          : parsed.state,
                             .redirect_uri = std::string(redirect_uri)};
}

pike::Result<LoopbackWaitOutcome> WaitForOAuthCallbackOrStdin(
    pike::EventLoop& loop, const LoopbackWaitParams& params) {
  auto bound =
      BindLoopbackListener(params.callback_host, params.preferred_port);
  std::uint16_t port = params.preferred_port;
  pike::UniqueFd listen_fd{};
  if (bound.has_value()) {
    listen_fd = std::move(bound->fd);
    port = bound->port;
  }
  const std::string redirect_uri =
      pike::StrCat({"http://", params.redirect_host, ":", std::to_string(port),
                    params.callback_path});
  const std::string auth_url = params.build_authorize_url(redirect_uri);
  EmitOut("Open this URL in your browser to sign in:");
  EmitOut("  " + auth_url);
  EmitOut("Waiting for OAuth callback on " + redirect_uri +
          " (or paste the redirect URL / code and press Enter)...");
  std::fflush(stdout);
  if (!params.no_browser && !EnvTruthy("PIKE_OAUTH_NO_BROWSER")) {
    TryOpenBrowser(loop, auth_url);
  }

  OAuthLoopbackWaiter waiter{
      .loop = loop,
      .params = params,
      .redirect_uri = redirect_uri,
      .wait_op = loop.CreateOp(),
      .listen_fd = std::move(listen_fd),
  };

  if (waiter.listen_fd.Valid()) {
    const int lfd = waiter.listen_fd.Get();
    if (!loop.RegisterFd(lfd, EPOLLIN, [&waiter, lfd](std::uint32_t) {
          waiter.AcceptClients(lfd);
        })) {
      (void)waiter.listen_fd.Close();
    }
  }

  const int saved_stdin_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  const bool stdin_nonblock_ok =
      saved_stdin_flags >= 0 &&
      ::fcntl(STDIN_FILENO, F_SETFL, saved_stdin_flags | O_NONBLOCK) == 0;
  if (stdin_nonblock_ok) {
    if (loop.RegisterFd(STDIN_FILENO, EPOLLIN | EPOLLHUP,
                        [&waiter](std::uint32_t) { waiter.OnStdinReadable(); })
            .has_value()) {
      waiter.stdin_registered = true;
    } else if (!waiter.listen_fd.Valid()) {
      return ReadFallbackOAuthStdin(saved_stdin_flags, params.expected_state,
                                    redirect_uri);
    }
  }

  const auto waited =
      loop.RunUntil(waiter.wait_op, pike::EventLoop::Now() + params.timeout);
  waiter.CleanupFds();
  if (stdin_nonblock_ok &&
      ::fcntl(STDIN_FILENO, F_SETFL, saved_stdin_flags) != 0) {
    EmitErr("Warning: failed to restore stdin flags after OAuth wait");
  }
  if (waiter.outcome.has_value()) return std::move(*waiter.outcome);
  if (!waited.has_value()) {
    return Fail(ErrorCode::kTimeout,
                "Timed out waiting for OAuth authorization callback");
  }
  return Fail(ErrorCode::kAuthError, "OAuth authorization did not complete");
}

struct OAuthLoginOptions {
  bool no_browser{false};
  bool device_code{false};
  std::optional<std::string> redirect_url{};
  std::optional<std::string> authorize_url{};
  std::optional<std::string> token_url{};
  std::optional<std::string> device_code_url{};
  std::optional<std::string> client_id{};
  std::optional<std::string> scope{};
  std::optional<std::uint16_t> callback_port{};
  std::chrono::milliseconds timeout{std::chrono::seconds{300}};
};

std::string PickOverride(const std::optional<std::string>& flag,
                         const char* env_name, std::string_view def_val) {
  if (flag.has_value() && !flag->empty()) return *flag;
  if (auto e = ReadEnvOrEmpty(env_name); !e.empty()) return e;
  return std::string{def_val};
}

std::uint16_t PickPortOverride(const std::optional<std::uint16_t>& flag,
                               const char* env_name, std::uint16_t def_port) {
  if (flag.has_value()) return *flag;
  if (auto e = ReadEnvOrEmpty(env_name); !e.empty()) {
    if (auto p = detail::ParseUnsignedInt<std::uint16_t>(TrimAscii(e))) {
      return *p;
    }
  }
  return def_port;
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
  pike::ai::OAuthCredentialData cred{
      .access_token = std::string{*access},
      .refresh_token =
          std::string{root.GetString("refresh_token").value_or("")},
      .expires_at_unix_sec = expires_at,
      .token_endpoint = std::string{token_endpoint},
      .client_id = std::string{client_id},
      .scope = std::string{root.GetString("scope").value_or(default_scope)},
      .account_id = ExtractOpenAiAccountIdFromJwt(*access),
      .is_subscription = is_subscription,
  };
  return cred;
}

pike::Result<pike::ai::OAuthCredentialData> RunRfc8628DeviceCodeFlow(
    CliModelRuntime& cli_rt, std::string_view provider_name,
    std::string_view device_code_url, std::string_view token_url,
    std::string_view client_id, std::string_view scope, bool is_subscription,
    std::chrono::milliseconds timeout) {
  pike::HttpRequest dc_req;
  dc_req.method = "POST";
  dc_req.url = std::string{device_code_url};
  dc_req.headers.push_back({"accept", "application/json"});
  dc_req.headers.push_back(
      {"content-type", "application/x-www-form-urlencoded"});
  const std::array<std::pair<std::string_view, std::string_view>, 2> dc_params =
      {{{"client_id", client_id}, {"scope", scope}}};
  dc_req.body = BuildQueryString(dc_params);
  PIKE_ASSIGN_OR_RETURN(
      const auto dc_resp,
      PostHttpSync(cli_rt.loop, cli_rt.http, std::move(dc_req)));
  if (dc_resp.http_status < 200 || dc_resp.http_status >= 300) {
    return Fail(ErrorCode::kAuthError,
                "OAuth device code request failed (HTTP " +
                    std::to_string(dc_resp.http_status) + "): " +
                    std::string{TrimAscii(dc_resp.body).substr(0, 256)});
  }
  const auto doc = pike::json::ParseDoc(dc_resp.body);
  if (!doc || !doc->Root().IsObject()) {
    return Fail(ErrorCode::kParseError,
                "OAuth device code response is not valid JSON");
  }
  const auto root = doc->Root();
  const auto device_code = root.GetString("device_code");
  const auto user_code = root.GetString("user_code");
  const auto verification_uri = root.GetString("verification_uri");
  if (!device_code || device_code->empty() || !user_code ||
      user_code->empty() || !verification_uri || verification_uri->empty()) {
    return Fail(ErrorCode::kParseError,
                "OAuth device code response missing required fields");
  }
  std::int64_t interval_sec = root.GetInt64("interval").value_or(5);
  if (interval_sec < 0) interval_sec = 0;
  const std::int64_t expires_in = root.GetInt64("expires_in").value_or(900);
  EmitOut("Visit: " + std::string{*verification_uri});
  EmitOut("Enter code: " + std::string{*user_code});
  std::fflush(stdout);

  const auto deadline =
      pike::EventLoop::Now() +
      std::min(timeout, std::chrono::milliseconds{expires_in * 1000});
  while (pike::EventLoop::Now() < deadline) {
    if (interval_sec > 0) {
      SleepOnLoopSync(cli_rt.loop, std::chrono::seconds{interval_sec});
    }
    pike::HttpRequest poll_req;
    poll_req.method = "POST";
    poll_req.url = std::string{token_url};
    poll_req.headers.push_back({"accept", "application/json"});
    poll_req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    const std::array<std::pair<std::string_view, std::string_view>, 3>
        poll_params = {{
            {"client_id", client_id},
            {"device_code", *device_code},
            {"grant_type", "urn:ietf:params:oauth:grant-type:device_code"},
        }};
    poll_req.body = BuildQueryString(poll_params);
    PIKE_ASSIGN_OR_RETURN(
        const auto poll_resp,
        PostHttpSync(cli_rt.loop, cli_rt.http, std::move(poll_req)));
    const auto pdoc = pike::json::ParseDoc(poll_resp.body);
    if (pdoc && pdoc->Root().IsObject()) {
      const auto proot = pdoc->Root();
      if (const auto tok = proot.GetString("access_token");
          tok && !tok->empty()) {
        return ParseTokenEndpointJson(provider_name, poll_resp, token_url,
                                      client_id, scope, is_subscription);
      }
      if (const auto err = proot.GetString("error")) {
        if (*err == "authorization_pending") {
          if (interval_sec == 0) {
            SleepOnLoopSync(cli_rt.loop, std::chrono::milliseconds{25});
          }
          continue;
        }
        if (*err == "slow_down") {
          interval_sec += 5;
          continue;
        }
        const auto desc = proot.GetString("error_description").value_or("");
        return Fail(
            ErrorCode::kAuthError,
            "OAuth device flow failed (" + std::string{*err} + ")" +
                (desc.empty() ? std::string{} : (": " + std::string{desc})));
      }
    }
    if (poll_resp.http_status >= 400) {
      return Fail(ErrorCode::kAuthError,
                  "OAuth device token poll failed (HTTP " +
                      std::to_string(poll_resp.http_status) + ")");
    }
  }
  return Fail(ErrorCode::kTimeout, "OAuth device code authorization timed out");
}

int SaveOAuthAndReport(CliModelRuntime& cli_rt, const std::string& name,
                       const pike::ai::OAuthCredentialData& cred) {
  auto saved = cli_rt.Runtime().Providers().LoginOAuth(name, cred);
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved OAuth credentials for provider '" + saved->name + "' in " +
          saved->credentials_path + " (mode 0600)");
  return 0;
}

int RunDeviceCodeProviderOAuth(CliModelRuntime& cli_rt, const std::string& name,
                               const OAuthLoginOptions& opts,
                               std::string_view def_client,
                               std::string_view def_scope,
                               std::string_view def_dc_url,
                               std::string_view def_tok_url) {
  const std::string client_id =
      PickOverride(opts.client_id, "PIKE_OAUTH_CLIENT_ID", def_client);
  const std::string scope =
      PickOverride(opts.scope, "PIKE_OAUTH_SCOPE", def_scope);
  const std::string dc_url = PickOverride(
      opts.device_code_url, "PIKE_OAUTH_DEVICE_CODE_URL", def_dc_url);
  const std::string tok_url =
      PickOverride(opts.token_url, "PIKE_OAUTH_TOKEN_URL", def_tok_url);
  auto cred = RunRfc8628DeviceCodeFlow(cli_rt, name, dc_url, tok_url, client_id,
                                       scope, true, opts.timeout);
  if (!cred.has_value()) {
    EmitErr(pike::FormatError(cred.error()));
    return 1;
  }
  return SaveOAuthAndReport(cli_rt, name, *cred);
}

int RunOpenRouterOAuth(CliModelRuntime& cli_rt, const std::string& name,
                       const OAuthLoginOptions& opts,
                       const std::string& cb_host) {
  auto pkce = GeneratePkcePair();
  if (!pkce.has_value()) {
    EmitErr(pike::FormatError(pkce.error()));
    return 1;
  }
  const std::string auth_url =
      PickOverride(opts.authorize_url, "PIKE_OAUTH_AUTHORIZE_URL",
                   "https://openrouter.ai/auth");
  const std::string tok_url =
      PickOverride(opts.token_url, "PIKE_OAUTH_TOKEN_URL",
                   "https://openrouter.ai/api/v1/auth/keys");
  std::string code;
  if (opts.redirect_url.has_value()) {
    const auto parsed = ParseAuthorizationInput(*opts.redirect_url);
    if (!parsed.error.empty() || parsed.code.empty()) {
      EmitErr("Error: --redirect-url does not contain an authorization code");
      return 2;
    }
    code = parsed.code;
  } else {
    auto suffix = GenerateRandomBase64Url(12);
    const std::string path =
        "/oauth/callback/" + (suffix ? *suffix : std::string{"cb"});
    auto waited = WaitForOAuthCallbackOrStdin(
        cli_rt.loop,
        {.callback_host = cb_host,
         .redirect_host = "127.0.0.1",
         .preferred_port = PickPortOverride(opts.callback_port,
                                            "PIKE_OAUTH_CALLBACK_PORT", 0),
         .callback_path = path,
         .no_browser = opts.no_browser,
         .timeout = opts.timeout,
         .build_authorize_url = [&](std::string_view redir) {
           const std::array<std::pair<std::string_view, std::string_view>, 3>
               q = {{{"callback_url", redir},
                     {"code_challenge", pkce->challenge},
                     {"code_challenge_method", "S256"}}};
           return auth_url + "?" + BuildQueryString(q);
         }});
    if (!waited.has_value()) {
      EmitErr(pike::FormatError(waited.error()));
      return 1;
    }
    code = waited->code;
  }
  pike::HttpRequest req;
  req.method = "POST";
  req.url = tok_url;
  req.headers.push_back({"accept", "application/json"});
  req.headers.push_back({"content-type", "application/json"});
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.Field("code_verifier", pkce->verifier);
  w.Field("code_challenge_method", "S256");
  w.EndObject();
  req.body = w.Finish();
  auto resp = PostHttpSync(cli_rt.loop, cli_rt.http, std::move(req));
  if (!resp.has_value()) {
    EmitErr(pike::FormatError(resp.error()));
    return 1;
  }
  if (resp->http_status < 200 || resp->http_status >= 300) {
    EmitErr("Error: OpenRouter OAuth key exchange failed (HTTP " +
            std::to_string(resp->http_status) + ")");
    return 1;
  }
  const auto doc = pike::json::ParseDoc(resp->body);
  const auto key = (doc && doc->Root().IsObject())
                       ? (doc->Root().GetString("key")
                              ? doc->Root().GetString("key")
                              : doc->Root().GetString("access_token"))
                       : std::nullopt;
  if (!key || key->empty()) {
    EmitErr("Error: OpenRouter OAuth response missing key");
    return 1;
  }
  auto saved = cli_rt.Runtime().Providers().Login(name, *key);
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved API key for provider '" + saved->name + "' via OAuth in " +
          saved->credentials_path + " (mode 0600)");
  return 0;
}

struct PkceProviderDefaults {
  std::string_view auth_url{};
  std::string_view tok_url{};
  std::string_view client_id{};
  std::string_view scope{};
  std::uint16_t port{0};
  std::string_view cb_path{"/callback"};
};

PkceProviderDefaults GetPkceProviderDefaults(bool is_anthropic,
                                             bool is_openai) {
  if (is_anthropic) {
    return {.auth_url = "https://claude.ai/oauth/authorize",
            .tok_url = "https://platform.claude.com/v1/oauth/token",
            .client_id = "9d1c250a-e61b-44d9-88ed-5944d1962f5e",
            .scope =
                "org:create_api_key user:profile user:inference "
                "user:sessions:claude_code user:mcp_servers "
                "user:file_upload",
            .port = 53692,
            .cb_path = "/callback"};
  }
  if (is_openai) {
    return {.auth_url = "https://auth.openai.com/oauth/authorize",
            .tok_url = "https://auth.openai.com/oauth/token",
            .client_id = "app_EMoamEEZ73f0CkXaXp7hrann",
            .scope = "openid profile email offline_access",
            .port = 1455,
            .cb_path = "/auth/callback"};
  }
  return {.client_id = "pike", .cb_path = "/callback"};
}

pike::HttpRequest BuildPkceTokenExchangeRequest(
    bool is_anthropic, std::string_view tok_url, std::string_view client_id,
    std::string_view code, std::string_view state,
    std::string_view redirect_uri, std::string_view verifier) {
  pike::HttpRequest tok_req;
  tok_req.method = "POST";
  tok_req.url = std::string(tok_url);
  tok_req.headers.push_back({"accept", "application/json"});
  if (is_anthropic) {
    tok_req.headers.push_back({"content-type", "application/json"});
    pike::json::Writer w;
    w.BeginObject();
    w.Field("grant_type", "authorization_code");
    w.Field("client_id", client_id);
    w.Field("code", code);
    if (!state.empty()) w.Field("state", state);
    w.Field("redirect_uri", redirect_uri);
    w.Field("code_verifier", verifier);
    w.EndObject();
    tok_req.body = w.Finish();
  } else {
    tok_req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    const std::array<std::pair<std::string_view, std::string_view>, 5> form = {{
        {"grant_type", "authorization_code"},
        {"client_id", client_id},
        {"code", code},
        {"code_verifier", verifier},
        {"redirect_uri", redirect_uri},
    }};
    tok_req.body = BuildQueryString(form);
  }
  return tok_req;
}

int RunPkceCodeOAuth(CliModelRuntime& cli_rt, const std::string& name,
                     const OAuthLoginOptions& opts,
                     const std::string& cb_host) {
  const bool is_anthropic = (name == "anthropic");
  const bool is_openai = (name == "openai");
  if (!is_anthropic && !is_openai &&
      PickOverride(opts.token_url, "PIKE_OAUTH_TOKEN_URL", "").empty()) {
    EmitErr(
        "Error: OAuth login is built-in for anthropic, openai, openrouter, "
        "and github-copilot; pass --oauth-authorize-url and "
        "--oauth-token-url for custom provider '" +
        name + "'");
    return 2;
  }
  auto pkce = GeneratePkcePair();
  if (!pkce.has_value()) {
    EmitErr(pike::FormatError(pkce.error()));
    return 1;
  }
  auto rand_state = GenerateRandomBase64Url(16);
  const std::string expected_state =
      is_anthropic ? pkce->verifier
                   : (rand_state ? *rand_state : pkce->verifier);

  const auto defs = GetPkceProviderDefaults(is_anthropic, is_openai);
  const std::string auth_url = PickOverride(
      opts.authorize_url, "PIKE_OAUTH_AUTHORIZE_URL", defs.auth_url);
  const std::string tok_url =
      PickOverride(opts.token_url, "PIKE_OAUTH_TOKEN_URL", defs.tok_url);
  const std::string client_id =
      PickOverride(opts.client_id, "PIKE_OAUTH_CLIENT_ID", defs.client_id);
  const std::string scope =
      PickOverride(opts.scope, "PIKE_OAUTH_SCOPE", defs.scope);
  const std::uint16_t pref_port = PickPortOverride(
      opts.callback_port, "PIKE_OAUTH_CALLBACK_PORT", defs.port);

  LoopbackWaitOutcome waited{};
  if (opts.redirect_url.has_value()) {
    const auto parsed = ParseAuthorizationInput(*opts.redirect_url);
    if (!parsed.error.empty()) {
      EmitErr("Error: OAuth redirect contains error: " + parsed.error);
      return 1;
    }
    if (parsed.code.empty()) {
      EmitErr("Error: --redirect-url does not contain an authorization code");
      return 2;
    }
    waited.code = parsed.code;
    waited.state = parsed.state.empty() ? expected_state : parsed.state;
    const std::size_t q = opts.redirect_url->find('?');
    waited.redirect_uri =
        q == std::string::npos
            ? pike::StrCat({"http://localhost:", std::to_string(pref_port),
                            defs.cb_path})
            : opts.redirect_url->substr(0, q);
  } else {
    auto res = WaitForOAuthCallbackOrStdin(
        cli_rt.loop,
        {.callback_host = cb_host,
         .redirect_host = "localhost",
         .preferred_port = pref_port,
         .callback_path = std::string(defs.cb_path),
         .expected_state = expected_state,
         .no_browser = opts.no_browser,
         .timeout = opts.timeout,
         .build_authorize_url = [&](std::string_view redir) {
           std::vector<std::pair<std::string_view, std::string_view>> q = {
               {"response_type", "code"},
               {"client_id", client_id},
               {"redirect_uri", redir},
               {"scope", scope},
               {"code_challenge", pkce->challenge},
               {"code_challenge_method", "S256"},
               {"state", expected_state},
           };
           if (is_anthropic) q.emplace_back("code", "true");
           if (is_openai) {
             q.emplace_back("id_token_add_organizations", "true");
             q.emplace_back("codex_cli_simplified_flow", "true");
             q.emplace_back("originator", "pike");
           }
           return auth_url + "?" + BuildQueryString(q);
         }});
    if (!res.has_value()) {
      EmitErr(pike::FormatError(res.error()));
      return 1;
    }
    waited = std::move(*res);
  }

  auto tok_req = BuildPkceTokenExchangeRequest(
      is_anthropic, tok_url, client_id, waited.code, waited.state,
      waited.redirect_uri, pkce->verifier);
  auto tok_resp = PostHttpSync(cli_rt.loop, cli_rt.http, std::move(tok_req));
  if (!tok_resp.has_value()) {
    EmitErr(pike::FormatError(tok_resp.error()));
    return 1;
  }
  auto cred = ParseTokenEndpointJson(name, *tok_resp, tok_url, client_id, scope,
                                     is_anthropic || is_openai);
  if (!cred.has_value()) {
    EmitErr(pike::FormatError(cred.error()));
    return 1;
  }
  return SaveOAuthAndReport(cli_rt, name, *cred);
}

int RunOAuthLoginFlow(CliModelRuntime& cli_rt, const std::string& name,
                      const OAuthLoginOptions& opts) {
  const std::string cb_host =
      PickOverride(std::nullopt, "PIKE_OAUTH_CALLBACK_HOST", "127.0.0.1");
  if (name == "github-copilot") {
    return RunDeviceCodeProviderOAuth(
        cli_rt, name, opts, "Iv1.b507a08c87ecfe98", "read:user",
        "https://github.com/login/device/code",
        "https://github.com/login/oauth/access_token");
  }
  if (name == "openrouter") {
    return RunOpenRouterOAuth(cli_rt, name, opts, cb_host);
  }
  if (name == "openai" && opts.device_code) {
    return RunDeviceCodeProviderOAuth(
        cli_rt, name, opts, "app_EMoamEEZ73f0CkXaXp7hrann",
        "openid profile email offline_access",
        "https://auth.openai.com/api/accounts/deviceauth/usercode",
        "https://auth.openai.com/oauth/token");
  }
  return RunPkceCodeOAuth(cli_rt, name, opts, cb_host);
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
