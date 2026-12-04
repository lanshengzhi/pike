#include "pike/cli/ProviderCommand.hpp"

#include "CliModelRuntime.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike_json/JsonWrite.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::cli {

namespace provider_list_wire {

struct ProviderListItemWire {
  std::string name{};
  std::string protocol{};
  std::string base_url{};
  std::string endpoint_url{};
  bool is_preset{false};
  bool configured{false};
  bool ready{false};
  std::string auth_source{};
  std::size_t model_count{0};
  std::optional<std::string> missing_reason{};
};

struct ProviderListWire {
  std::optional<std::string> default_model{};
  std::vector<ProviderListItemWire> providers{};
};

}  // namespace provider_list_wire

namespace {
namespace provider_cmd {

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

void EmitLine(std::string_view text, FILE* stream) {
  std::fwrite(text.data(), 1, text.size(), stream);
  std::fputc('\n', stream);
}

void EmitOut(std::string_view text) { EmitLine(text, stdout); }

void EmitErr(std::string_view text) { EmitLine(text, stderr); }

void EmitPrompt(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

bool IsEnvVarNonEmpty(const std::string& name) noexcept {
  if (name.empty()) {
    return false;
  }
  const char* raw = std::getenv(name.c_str());
  return raw != nullptr && raw[0] != '\0';
}

bool IsStdinTty() noexcept { return ::isatty(STDIN_FILENO) != 0; }

bool IsStdoutTty() noexcept { return ::isatty(STDOUT_FILENO) != 0; }

// RAII guard disabling terminal echo for masked secret prompts on a TTY.
class ScopedEchoOff {
 public:
  explicit ScopedEchoOff(int fd) noexcept : fd_(fd) {
    if (fd_ >= 0 && ::isatty(fd_) != 0 && ::tcgetattr(fd_, &saved_) == 0) {
      termios next = saved_;
      next.c_lflag &= ~static_cast<tcflag_t>(ECHO);
      active_ = ::tcsetattr(fd_, TCSANOW, &next) == 0;
    }
  }

  ~ScopedEchoOff() {
    if (active_) {
      (void)::tcsetattr(fd_, TCSANOW, &saved_);
    }
  }

  ScopedEchoOff(const ScopedEchoOff&) = delete;
  ScopedEchoOff& operator=(const ScopedEchoOff&) = delete;
  ScopedEchoOff(ScopedEchoOff&&) = delete;
  ScopedEchoOff& operator=(ScopedEchoOff&&) = delete;

 private:
  int fd_{-1};
  termios saved_{};
  bool active_{false};
};

class InputReader {
 public:
  std::optional<std::string> ReadLine(bool masked) {
    const bool mask_input = masked && IsStdinTty();
    std::optional<ScopedEchoOff> guard;
    if (mask_input) {
      guard.emplace(STDIN_FILENO);
    }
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
    if (mask_input) {
      std::fputc('\n', stdout);
      std::fflush(stdout);
    }
    if (!read_any) {
      return std::nullopt;
    }
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    return line;
  }

  std::string ReadAll() {
    std::string content;
    std::array<char, 4096> buf{};
    while (true) {
      const std::size_t n = std::fread(buf.data(), 1, buf.size(), stdin);
      if (n > 0) {
        content.append(buf.data(), n);
      }
      if (n < buf.size()) {
        break;
      }
    }
    return content;
  }
};

constexpr std::string_view kHelpText =
    "Usage:\n"
    "  pike provider list [--json]\n"
    "  pike provider add                                   (interactive "
    "wizard)\n"
    "  pike provider add <name> [--url <url>] [--protocol <proto>]\n"
    "                    [--api-key-stdin | --api-key-env <VAR> | --no-auth]\n"
    "                    [--allow-insecure-http] [--default-model <id>]\n"
    "  pike provider login <name> [--api-key-stdin]\n"
    "  pike provider logout <name>\n"
    "  pike provider remove <name>\n"
    "  pike provider test <name>\n\n"
    "Protocols:\n"
    "  openai_chat_completions, anthropic_messages, openai_responses,\n"
    "  gemini_generate_content\n\n"
    "Security:\n"
    "  Plaintext --api-key <secret> is intentionally unsupported.\n"
    "  Pass secrets via --api-key-stdin, --api-key-env <VAR>, or the masked "
    "prompt.\n";

constexpr std::chrono::milliseconds kProbeConnectTimeout{3000};
constexpr std::chrono::milliseconds kProbeTotalTimeout{10000};
constexpr std::chrono::milliseconds kProbeWaitBudget{12000};

pike::Result<std::unique_ptr<detail::CliModelRuntime>> OpenProviderRuntime() {
  return detail::CliModelRuntime::Open();
}

std::size_t DisplayWidth(std::string_view text) noexcept {
  std::size_t width = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) {
      ++width;
    }
  }
  return width;
}

std::string PadRight(std::string_view text, std::size_t width) {
  std::string out{text};
  if (const std::size_t w = DisplayWidth(text); w < width) {
    out.append(width - w, ' ');
  }
  return out;
}

std::string JoinStrings(const std::vector<std::string>& items,
                        std::string_view sep) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.append(sep);
    }
    out.append(items[i]);
  }
  return out;
}

void EmitPlaintextKeyRejection() {
  EmitErr(
      "Error: plaintext --api-key is not supported to avoid exposing secrets "
      "in shell history or process listings; use --api-key-stdin, "
      "--api-key-env <VAR>, or the masked interactive prompt.");
}

bool MatchesOption(std::string_view arg, std::string_view name) noexcept {
  return arg == name || (arg.size() > name.size() && arg.starts_with(name) &&
                         arg[name.size()] == '=');
}

std::optional<std::string> TakeOptionValue(
    std::span<const std::string_view> args, std::size_t& i,
    std::string_view flag_name) {
  const std::string_view arg = args[i];
  if (const std::size_t eq = arg.find('='); eq != std::string_view::npos) {
    return std::string{arg.substr(eq + 1)};
  }
  if (i + 1 >= args.size()) {
    EmitErr("Error: missing value for " + std::string{flag_name});
    return std::nullopt;
  }
  return std::string{args[++i]};
}

bool IsYesAnswer(std::string_view input) {
  const std::string lower = ToLowerAscii(TrimAscii(input));
  return lower == "y" || lower == "yes";
}

std::optional<std::size_t> ParseOneBasedIndex(std::string_view text,
                                              std::size_t max_value) {
  const std::string_view trimmed = TrimAscii(text);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  std::size_t val = 0;
  const auto [ptr, ec] =
      std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val);
  if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size() || val < 1 ||
      val > max_value) {
    return std::nullopt;
  }
  return val;
}

std::optional<std::string> PromptWizardLine(InputReader& reader,
                                            std::string_view prompt,
                                            bool masked,
                                            std::string_view eof_err) {
  EmitPrompt(prompt);
  auto line = reader.ReadLine(masked);
  if (!line.has_value()) {
    EmitErr(eof_err);
    return std::nullopt;
  }
  return line;
}

// Parses `<name>` (plus optional `--api-key-stdin` for `login`). Returns
// `std::nullopt` on success; otherwise the exit code to return immediately.
std::optional<int> ParseSingleNameArgs(std::span<const std::string_view> args,
                                       std::string_view subcmd,
                                       bool* api_key_stdin_out,
                                       std::string& name_out) {
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(kHelpText);
      return 0;
    }
    if (api_key_stdin_out != nullptr) {
      if (MatchesOption(arg, "--api-key")) {
        EmitPlaintextKeyRejection();
        return 2;
      }
      if (arg == "--api-key-stdin") {
        *api_key_stdin_out = true;
        continue;
      }
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'");
      return 2;
    }
    if (name_out.empty()) {
      name_out = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'");
    return 2;
  }
  if (name_out.empty()) {
    EmitErr("Error: pike provider " + std::string{subcmd} +
            " requires a provider <name>");
    return 2;
  }
  return std::nullopt;
}

void PrintProbeSuccess(const ProviderProbeResult& probe) {
  EmitOut("Probed " + probe.endpoint_url + ": HTTP " +
          std::to_string(probe.http_status) + " (" +
          std::to_string(probe.latency_ms) + "ms), " +
          std::to_string(probe.model_count) + " model(s)");
  if (!probe.sample_model_ids.empty()) {
    EmitOut("  samples: " + JoinStrings(probe.sample_model_ids, ", "));
  }
}

void PrintProbeFailure(std::string_view name,
                       const ProviderProbeResult& probe) {
  std::string msg = "Error: live /models probe failed for provider '" +
                    std::string{name} + "'";
  if (!probe.endpoint_url.empty()) {
    msg += " (" + probe.endpoint_url;
    if (probe.http_status > 0) {
      msg += ", HTTP " + std::to_string(probe.http_status);
    }
    msg += ", " + std::to_string(probe.latency_ms) + "ms)";
  }
  if (!probe.error_message.empty()) {
    msg += ": " + probe.error_message;
  }
  EmitErr(msg);
}

int SaveAndPrintProvider(pike::ai::ModelRuntime& runtime,
                         const AddProviderRequest& req) {
  auto saved = runtime.Providers().Add(req);
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved provider '" + saved->name + "' (" +
          std::string{pike::ai::ProviderProtocolName(saved->protocol)} +
          " -> " + saved->base_url + ") to " + saved->config_path);
  if (saved->credential_saved) {
    EmitOut("Stored API key in " + saved->credentials_path + " (mode 0600)");
  }
  if (saved->default_model.has_value()) {
    EmitOut("Set default_model = " + *saved->default_model);
  }
  return 0;
}

bool CanProbeAuth(const pike::ai::ModelRuntime& runtime, ProviderAuthMode mode,
                  const std::string& api_key_env) {
  if (runtime.Catalog().IsOffline()) {
    return false;
  }
  return mode == ProviderAuthMode::kStoredKey ||
         mode == ProviderAuthMode::kNoAuth ||
         (mode == ProviderAuthMode::kEnvVar && IsEnvVarNonEmpty(api_key_env));
}

std::string_view ProtocolWireName(const pike::ai::ProviderStatus& st) noexcept {
  return st.protocol.has_value() ? pike::ai::ProviderProtocolName(*st.protocol)
                                 : std::string_view{st.protocol_name};
}

std::string_view ProtocolDisplayName(
    const pike::ai::ProviderStatus& st) noexcept {
  if (st.protocol.has_value()) {
    return pike::ai::ProviderProtocolName(*st.protocol);
  }
  return !st.protocol_name.empty() ? std::string_view{st.protocol_name}
                                   : std::string_view{"<invalid>"};
}

int CmdList(std::span<const std::string_view> args) {
  bool json_mode = false;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(kHelpText);
      return 0;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    EmitErr("Error: unknown option '" + std::string{arg} + "'");
    return 2;
  }

  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  const auto catalog = (*cli_rt)->Runtime().Catalog();
  for (const std::string& w : catalog.Diagnostics()) {
    EmitErr("Warning: " + w);
  }

  const std::string default_model_str = catalog.DefaultModel();
  const std::vector<pike::ai::ProviderStatus> providers =
      catalog.ProviderStatuses();

  if (json_mode) {
    provider_list_wire::ProviderListWire wire{
        .default_model = default_model_str.empty()
                             ? std::nullopt
                             : std::optional<std::string>{default_model_str},
    };
    wire.providers.reserve(providers.size());
    for (const pike::ai::ProviderStatus& st : providers) {
      wire.providers.push_back(provider_list_wire::ProviderListItemWire{
          .name = st.name,
          .protocol = std::string{ProtocolWireName(st)},
          .base_url = st.base_url,
          .endpoint_url = st.endpoint_url,
          .is_preset = st.is_preset,
          .configured = st.configured,
          .ready = st.ready,
          .auth_source =
              std::string{pike::ai::ProviderAuthSourceName(st.auth_source)},
          .model_count = st.model_count,
          .missing_reason = (!st.ready && !st.missing_reason.empty())
                                ? std::optional<std::string>{st.missing_reason}
                                : std::nullopt,
      });
    }
    auto encoded = pike::json::Write(wire);
    if (!encoded.has_value()) {
      EmitErr("Error: failed to serialize provider list as JSON");
      return 1;
    }
    EmitOut(*encoded);
    return 0;
  }

  std::vector<const pike::ai::ProviderStatus*> ready_list;
  std::vector<const pike::ai::ProviderStatus*> inactive_list;
  bool any_invalid_protocol = false;
  for (const pike::ai::ProviderStatus& st : providers) {
    (st.ready ? ready_list : inactive_list).push_back(&st);
    if (!st.ready && !st.protocol.has_value()) {
      any_invalid_protocol = true;
    }
  }

  if (ready_list.empty()) {
    EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
  } else {
    using Row = std::array<std::string, 6>;
    std::vector<Row> rows;
    rows.reserve(ready_list.size() + 1);
    rows.push_back(
        {"provider", "status", "protocol", "auth", "models", "endpoint"});
    for (const auto* st : ready_list) {
      rows.push_back({
          st->name,
          "ready",
          std::string{ProtocolDisplayName(*st)},
          std::string{pike::ai::ProviderAuthSourceName(st->auth_source)},
          st->model_count > 0 ? std::to_string(st->model_count)
                              : std::string{"—"},
          st->base_url,
      });
    }
    std::array<std::size_t, 5> widths{};
    for (const Row& r : rows) {
      for (std::size_t c = 0; c < widths.size(); ++c) {
        widths[c] = std::max(widths[c], DisplayWidth(r[c]));
      }
    }
    for (const Row& r : rows) {
      EmitOut(PadRight(r[0], widths[0]) + "  " + PadRight(r[1], widths[1]) +
              "  " + PadRight(r[2], widths[2]) + "  " +
              PadRight(r[3], widths[3]) + "  " + PadRight(r[4], widths[4]) +
              "  " + r[5]);
    }
  }

  if (!inactive_list.empty()) {
    const bool dim_ansi = IsStdoutTty();
    EmitOut("");
    EmitOut(any_invalid_protocol
                ? "Inactive providers (missing credentials or invalid "
                  "configuration):"
                : "Inactive providers (missing credentials):");
    std::size_t w_name = 0;
    std::size_t w_kind = 0;
    std::size_t w_proto = 0;
    for (const auto* st : inactive_list) {
      w_name = std::max(w_name, st->name.size());
      w_kind = std::max(
          w_kind,
          std::string_view{st->is_preset ? "preset" : "configured"}.size());
      w_proto = std::max(w_proto, ProtocolDisplayName(*st).size());
    }
    for (const auto* st : inactive_list) {
      const std::string_view kind = st->is_preset ? "preset" : "configured";
      std::string line =
          "  " + PadRight(st->name, w_name) + "  " + PadRight(kind, w_kind) +
          "  " + PadRight(ProtocolDisplayName(*st), w_proto) + "  " +
          std::string{pike::ai::ProviderAuthSourceName(st->auth_source)} +
          "  " + st->base_url;
      if (!st->missing_reason.empty()) {
        line += "  (" + st->missing_reason + ")";
      }
      EmitOut(dim_ansi ? ("\x1b[2m" + line + "\x1b[0m") : line);
    }
    EmitOut(
        "Hint: run 'pike provider login <name>' for a preset, or "
        "'pike provider add' to configure a custom gateway.");
  }
  return 0;
}

constexpr std::string_view kWizardEof = "Error: aborted provider setup (EOF)";

struct WizardProviderChoice {
  std::string name{};
  const pike::ai::ProviderPreset* preset{nullptr};
};

int PromptWizardProvider(InputReader& reader,
                         WizardProviderChoice& choice_out) {
  const auto presets = pike::ai::ProviderPresets();
  EmitOut("Select provider preset or custom gateway:");
  for (std::size_t i = 0; i < presets.size(); ++i) {
    EmitOut("  " + std::to_string(i + 1) + ") " + std::string{presets[i].name} +
            " (" + std::string{presets[i].default_base_url} + ")");
  }
  EmitOut("  " + std::to_string(presets.size() + 1) + ") custom gateway");
  auto choice_line =
      PromptWizardLine(reader,
                       "Choice [1-" + std::to_string(presets.size() + 1) +
                           " or provider name]: ",
                       /*masked=*/false, kWizardEof);
  if (!choice_line.has_value()) {
    return 1;
  }
  const std::string_view choice = TrimAscii(*choice_line);
  if (const auto idx = ParseOneBasedIndex(choice, presets.size() + 1);
      idx.has_value()) {
    if (*idx <= presets.size()) {
      choice_out.preset = &presets[*idx - 1];
      choice_out.name = std::string{choice_out.preset->name};
    } else {
      auto custom_line = PromptWizardLine(reader, "Custom provider name: ",
                                          /*masked=*/false, kWizardEof);
      if (!custom_line.has_value()) {
        return 1;
      }
      choice_out.name = std::string{TrimAscii(*custom_line)};
    }
  } else {
    choice_out.name = std::string{choice};
    choice_out.preset = pike::ai::FindProviderPreset(choice_out.name);
  }
  if (auto st = pike::ai::ValidateProviderName(choice_out.name);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()));
    return 2;
  }
  return 0;
}

int PromptWizardUrl(InputReader& reader, const pike::ai::ProviderPreset* preset,
                    ProviderUrlCheck& url_out, bool& allow_insecure_out) {
  const std::string default_url =
      preset != nullptr ? std::string{preset->default_base_url} : std::string{};
  const std::string prompt =
      !default_url.empty()
          ? ("Endpoint base URL [" + default_url + "]: ")
          : "Endpoint base URL (e.g. http://127.0.0.1:4000/v1): ";
  auto url_line =
      PromptWizardLine(reader, prompt, /*masked=*/false, kWizardEof);
  if (!url_line.has_value()) {
    return 1;
  }
  std::string raw_url{TrimAscii(*url_line)};
  if (raw_url.empty()) {
    raw_url = default_url;
  }

  allow_insecure_out = false;
  auto url_check =
      pike::ai::ValidateAndNormalizeUrl(raw_url, /*allow_insecure_http=*/false);
  if (url_check.has_value()) {
    url_out = std::move(*url_check);
    return 0;
  }

  auto insecure_check =
      pike::ai::ValidateAndNormalizeUrl(raw_url, /*allow_insecure_http=*/true);
  if (!insecure_check.has_value() || !insecure_check->is_insecure_http) {
    EmitErr(pike::FormatError(url_check.error()));
    return 2;
  }

  EmitOut("Warning: '" + insecure_check->normalized_url +
          "' uses unencrypted plaintext http:// over a non-loopback host.");
  EmitPrompt("Allow insecure plaintext HTTP? [y/N]: ");
  auto confirm = reader.ReadLine(/*masked=*/false);
  if (!confirm.has_value() || !IsYesAnswer(*confirm)) {
    EmitErr("Error: aborted insecure HTTP provider setup.");
    return 1;
  }
  allow_insecure_out = true;
  url_out = std::move(*insecure_check);
  return 0;
}

int PromptWizardProtocol(InputReader& reader, std::string_view name,
                         std::string_view normalized_url,
                         ProviderProtocol& proto_out) {
  const ProviderProtocol inferred_proto =
      pike::ai::InferDefaultProtocol(name, normalized_url);
  constexpr std::array<ProviderProtocol, 4> kProtos = {
      ProviderProtocol::kOpenAiChatCompletions,
      ProviderProtocol::kAnthropicMessages,
      ProviderProtocol::kOpenAiResponses,
      ProviderProtocol::kGeminiGenerateContent,
  };
  auto proto_line = PromptWizardLine(
      reader,
      "Protocol [" +
          std::string{pike::ai::ProviderProtocolName(inferred_proto)} +
          "] (1=openai_chat_completions, 2=anthropic_messages, "
          "3=openai_responses, 4=gemini_generate_content): ",
      /*masked=*/false, kWizardEof);
  if (!proto_line.has_value()) {
    return 1;
  }
  proto_out = inferred_proto;
  const std::string_view ptrim = TrimAscii(*proto_line);
  if (ptrim.empty()) {
    return 0;
  }
  if (const auto idx = ParseOneBasedIndex(ptrim, kProtos.size());
      idx.has_value()) {
    proto_out = kProtos[*idx - 1];
    return 0;
  }
  if (const auto parsed = pike::ai::ParseProviderProtocol(ptrim);
      parsed.has_value()) {
    proto_out = *parsed;
    return 0;
  }
  EmitErr("Error: unknown protocol '" + std::string{ptrim} + "'");
  return 2;
}

struct WizardAuthChoice {
  ProviderAuthMode mode{ProviderAuthMode::kStoredKey};
  std::string api_key{};
  std::string api_key_env{};
};

int PromptWizardAuth(InputReader& reader, bool is_loopback,
                     const pike::ai::ProviderPreset* preset,
                     WizardAuthChoice& auth_out) {
  const std::string_view prompt =
      is_loopback
          ? "Auth mode [1] (1=no-auth loopback, 2=save API key in 0600 store, "
            "3=env var): "
          : "Auth mode [1] (1=save API key in 0600 store, 2=env var): ";
  auto auth_line =
      PromptWizardLine(reader, prompt, /*masked=*/false, kWizardEof);
  if (!auth_line.has_value()) {
    return 1;
  }
  const std::string_view atrim = TrimAscii(*auth_line);
  if (is_loopback && (atrim.empty() || atrim == "1" || atrim == "no-auth")) {
    auth_out.mode = ProviderAuthMode::kNoAuth;
    return 0;
  }
  const std::string_view key_num = is_loopback ? "2" : "1";
  const std::string_view env_num = is_loopback ? "3" : "2";
  if ((!is_loopback && atrim.empty()) || atrim == key_num || atrim == "key" ||
      atrim == "stored") {
    auth_out.mode = ProviderAuthMode::kStoredKey;
  } else if (atrim == env_num || atrim == "env") {
    auth_out.mode = ProviderAuthMode::kEnvVar;
  } else {
    EmitErr("Error: invalid auth mode selection '" + std::string{atrim} + "'");
    return 2;
  }

  if (auth_out.mode == ProviderAuthMode::kStoredKey) {
    auto key_line = PromptWizardLine(reader, "API key (masked): ",
                                     /*masked=*/true, kWizardEof);
    if (!key_line.has_value()) {
      return 1;
    }
    auth_out.api_key = std::string{TrimAscii(*key_line)};
    if (auth_out.api_key.empty()) {
      EmitErr("Error: API key must not be empty");
      return 2;
    }
    return 0;
  }

  const std::string default_env = preset != nullptr
                                      ? std::string{preset->primary_api_key_env}
                                      : std::string{};
  const std::string env_prompt =
      !default_env.empty()
          ? ("Environment variable name [" + default_env + "]: ")
          : "Environment variable name (e.g. MY_GATEWAY_API_KEY): ";
  auto env_line =
      PromptWizardLine(reader, env_prompt, /*masked=*/false, kWizardEof);
  if (!env_line.has_value()) {
    return 1;
  }
  auth_out.api_key_env = std::string{TrimAscii(*env_line)};
  if (auth_out.api_key_env.empty()) {
    auth_out.api_key_env = default_env;
  }
  if (auto st = pike::ai::ValidateEnvVarName(auth_out.api_key_env);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()));
    return 2;
  }
  return 0;
}

std::optional<std::string> PromptWizardDefaultModel(
    InputReader& reader,
    const std::vector<pike::ai::ModelInfo>& discovered_models) {
  const std::size_t shown = std::min<std::size_t>(discovered_models.size(), 10);
  if (shown > 0) {
    EmitOut("Discovered models (choose default or press Enter to skip):");
    for (std::size_t i = 0; i < shown; ++i) {
      EmitOut("  " + std::to_string(i + 1) + ") " + discovered_models[i].id);
    }
    EmitPrompt("Default model [Enter to skip]: ");
  } else {
    EmitPrompt("Default model ID [Enter to skip]: ");
  }
  auto dm_line = reader.ReadLine(/*masked=*/false);
  if (!dm_line.has_value()) {
    return std::nullopt;
  }
  const std::string_view dm_trim = TrimAscii(*dm_line);
  if (dm_trim.empty()) {
    return std::nullopt;
  }
  if (shown > 0) {
    if (const auto idx = ParseOneBasedIndex(dm_trim, shown); idx.has_value()) {
      return discovered_models[*idx - 1].id;
    }
  }
  return std::string{dm_trim};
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

  InputReader reader;
  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }

  WizardProviderChoice provider_choice{};
  if (const int rc = PromptWizardProvider(reader, provider_choice); rc != 0) {
    return rc;
  }
  ProviderUrlCheck url_check{};
  bool allow_insecure_http = false;
  if (const int rc = PromptWizardUrl(reader, provider_choice.preset, url_check,
                                     allow_insecure_http);
      rc != 0) {
    return rc;
  }
  ProviderProtocol chosen_proto = ProviderProtocol::kOpenAiChatCompletions;
  if (const int rc = PromptWizardProtocol(
          reader, provider_choice.name, url_check.normalized_url, chosen_proto);
      rc != 0) {
    return rc;
  }
  WizardAuthChoice auth{};
  if (const int rc = PromptWizardAuth(reader, url_check.is_loopback,
                                      provider_choice.preset, auth);
      rc != 0) {
    return rc;
  }

  std::vector<pike::ai::ModelInfo> discovered_models;
  if (CanProbeAuth((*cli_rt)->Runtime(), auth.mode, auth.api_key_env)) {
    auto probed =
        detail::RunTaskSync((*cli_rt)->loop,
                            (*cli_rt)->Runtime().Providers().Probe(
                                CandidateProviderTarget{
                                    .name = provider_choice.name,
                                    .protocol = chosen_proto,
                                    .base_url = url_check.normalized_url,
                                    .api_key_env = auth.api_key_env,
                                    .api_key = auth.api_key,
                                    .allow_insecure_http = allow_insecure_http,
                                },
                                ProbeOptions{
                                    .save_cache = true,
                                    .connect_timeout = kProbeConnectTimeout,
                                    .total_timeout = kProbeTotalTimeout,
                                }),
                            kProbeWaitBudget);
    if (!probed.has_value()) {
      EmitErr(pike::FormatError(probed.error()));
      return 1;
    }
    if (probed->ok) {
      PrintProbeSuccess(*probed);
      discovered_models = std::move(probed->models);
    } else {
      PrintProbeFailure(provider_choice.name, *probed);
      EmitPrompt("Save provider configuration anyway? [y/N]: ");
      auto save_anyway = reader.ReadLine(/*masked=*/false);
      if (!save_anyway.has_value() || !IsYesAnswer(*save_anyway)) {
        EmitErr("Aborted without saving provider '" + provider_choice.name +
                "'.");
        return 1;
      }
    }
  }

  return SaveAndPrintProvider(
      (*cli_rt)->Runtime(),
      AddProviderRequest{
          .name = provider_choice.name,
          .base_url = url_check.normalized_url,
          .protocol = chosen_proto,
          .auth_mode = auth.mode,
          .api_key = auth.api_key,
          .api_key_env = auth.api_key_env,
          .allow_insecure_http = allow_insecure_http,
          .default_model = PromptWizardDefaultModel(reader, discovered_models),
      });
}

struct ParsedAddFlags {
  bool help_requested{false};
  std::string name{};
  std::string url{};
  std::optional<ProviderProtocol> protocol{};
  bool api_key_stdin{false};
  std::optional<std::string> api_key_env{};
  bool no_auth{false};
  bool allow_insecure_http{false};
  std::optional<std::string> default_model{};
};

bool ParseAddFlags(std::span<const std::string_view> args,
                   ParsedAddFlags& out) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-h" || arg == "--help") {
      out.help_requested = true;
      return true;
    }
    if (MatchesOption(arg, "--api-key")) {
      EmitPlaintextKeyRejection();
      return false;
    }
    if (MatchesOption(arg, "--url")) {
      auto v = TakeOptionValue(args, i, "--url");
      if (!v.has_value()) {
        return false;
      }
      out.url = std::move(*v);
    } else if (MatchesOption(arg, "--protocol")) {
      auto v = TakeOptionValue(args, i, "--protocol");
      if (!v.has_value()) {
        return false;
      }
      auto parsed = pike::ai::ParseProviderProtocol(*v);
      if (!parsed.has_value()) {
        EmitErr("Error: unknown protocol '" + *v +
                "'; expected openai_chat_completions, anthropic_messages, "
                "openai_responses, or gemini_generate_content");
        return false;
      }
      out.protocol = parsed;
    } else if (arg == "--api-key-stdin") {
      out.api_key_stdin = true;
    } else if (MatchesOption(arg, "--api-key-env")) {
      auto v = TakeOptionValue(args, i, "--api-key-env");
      if (!v.has_value()) {
        return false;
      }
      out.api_key_env = std::move(*v);
    } else if (arg == "--no-auth") {
      out.no_auth = true;
    } else if (arg == "--allow-insecure-http") {
      out.allow_insecure_http = true;
    } else if (MatchesOption(arg, "--default-model")) {
      auto v = TakeOptionValue(args, i, "--default-model");
      if (!v.has_value()) {
        return false;
      }
      out.default_model = std::move(*v);
    } else if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'");
      return false;
    } else if (out.name.empty()) {
      out.name = std::string{arg};
    } else {
      EmitErr("Error: unexpected positional argument '" + std::string{arg} +
              "'");
      return false;
    }
  }
  return true;
}

int CmdAdd(std::span<const std::string_view> args) {
  if (args.empty()) {
    return RunAddWizard();
  }
  ParsedAddFlags flags{};
  if (!ParseAddFlags(args, flags)) {
    return 2;
  }
  if (flags.help_requested) {
    EmitOut(kHelpText);
    return 0;
  }
  if (flags.name.empty()) {
    EmitErr("Error: pike provider add requires a provider <name>");
    return 2;
  }
  if (auto st = pike::ai::ValidateProviderName(flags.name); !st.has_value()) {
    EmitErr(pike::FormatError(st.error()));
    return 2;
  }
  if ((flags.api_key_stdin ? 1 : 0) + (flags.api_key_env.has_value() ? 1 : 0) +
          (flags.no_auth ? 1 : 0) >
      1) {
    EmitErr(
        "Error: --api-key-stdin, --api-key-env, and --no-auth are mutually "
        "exclusive");
    return 2;
  }

  const pike::ai::ProviderPreset* preset =
      pike::ai::FindProviderPreset(flags.name);
  if (flags.url.empty()) {
    if (preset != nullptr && !preset->default_base_url.empty()) {
      flags.url = std::string{preset->default_base_url};
    } else {
      EmitErr("Error: --url <url> is required for custom provider '" +
              flags.name + "'");
      return 2;
    }
  }
  auto url_check =
      pike::ai::ValidateAndNormalizeUrl(flags.url, flags.allow_insecure_http);
  if (!url_check.has_value()) {
    EmitErr(pike::FormatError(url_check.error()));
    return 2;
  }

  const ProviderProtocol resolved_protocol = flags.protocol.value_or(
      pike::ai::InferDefaultProtocol(flags.name, url_check->normalized_url));

  ProviderAuthMode auth_mode = ProviderAuthMode::kNoAuth;
  std::string api_key;
  std::string resolved_env;
  if (flags.api_key_stdin) {
    auth_mode = ProviderAuthMode::kStoredKey;
    InputReader reader;
    api_key = std::string{TrimAscii(reader.ReadAll())};
    if (api_key.empty()) {
      EmitErr("Error: --api-key-stdin received an empty API key on stdin");
      return 2;
    }
  } else if (flags.api_key_env.has_value()) {
    auth_mode = ProviderAuthMode::kEnvVar;
    resolved_env = std::string{TrimAscii(*flags.api_key_env)};
    if (auto st = pike::ai::ValidateEnvVarName(resolved_env); !st.has_value()) {
      EmitErr(pike::FormatError(st.error()));
      return 2;
    }
  } else if (flags.no_auth) {
    if (!url_check->is_loopback) {
      EmitErr(
          "Error: --no-auth is only supported for loopback endpoints "
          "(localhost, 127.0.0.1, [::1]); use --api-key-stdin or "
          "--api-key-env <VAR> for remote endpoints.");
      return 2;
    }
  } else if (!url_check->is_loopback) {
    EmitErr("Error: non-loopback provider '" + flags.name +
            "' requires --api-key-stdin or --api-key-env <VAR>");
    return 2;
  }

  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  if (CanProbeAuth((*cli_rt)->Runtime(), auth_mode, resolved_env)) {
    auto probed = detail::RunTaskSync(
        (*cli_rt)->loop,
        (*cli_rt)->Runtime().Providers().Probe(
            CandidateProviderTarget{
                .name = flags.name,
                .protocol = resolved_protocol,
                .base_url = url_check->normalized_url,
                .api_key_env = resolved_env,
                .api_key = api_key,
                .allow_insecure_http = flags.allow_insecure_http,
            },
            ProbeOptions{
                .save_cache = true,
                .connect_timeout = kProbeConnectTimeout,
                .total_timeout = kProbeTotalTimeout,
            }),
        kProbeWaitBudget);
    if (!probed.has_value()) {
      EmitErr(pike::FormatError(probed.error()));
      return 1;
    }
    if (!probed->ok) {
      PrintProbeFailure(flags.name, *probed);
      return 1;
    }
    PrintProbeSuccess(*probed);
  } else if (auth_mode == ProviderAuthMode::kEnvVar &&
             !IsEnvVarNonEmpty(resolved_env) &&
             !(*cli_rt)->Runtime().Catalog().IsOffline()) {
    EmitOut("Note: skipped live /models probe because environment variable '" +
            resolved_env + "' is not currently set.");
  }

  return SaveAndPrintProvider(
      (*cli_rt)->Runtime(),
      AddProviderRequest{
          .name = flags.name,
          .base_url = url_check->normalized_url,
          .protocol = resolved_protocol,
          .auth_mode = auth_mode,
          .api_key = api_key,
          .api_key_env = resolved_env,
          .allow_insecure_http = flags.allow_insecure_http,
          .default_model = flags.default_model,
      });
}

int CmdLogin(std::span<const std::string_view> args) {
  std::string name;
  bool api_key_stdin = false;
  if (auto rc = ParseSingleNameArgs(args, "login", &api_key_stdin, name)) {
    return *rc;
  }
  if (auto st = pike::ai::ValidateProviderName(name); !st.has_value()) {
    EmitErr(pike::FormatError(st.error()));
    return 1;
  }
  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  const auto existing = (*cli_rt)->Runtime().Catalog().FindProvider(name);
  if (!existing.has_value()) {
    const pike::Status err =
        pike::Fail(pike::ErrorCode::kNotFound,
                   "Unknown provider '" + name + "'. Run 'pike provider add " +
                       name + " --url <url>' first.");
    EmitErr(pike::FormatError(err.error()));
    return 1;
  }
  if (!existing->protocol.has_value()) {
    const pike::Status err =
        pike::Fail(pike::ErrorCode::kInvalidArgument,
                   "Invalid protocol '" + existing->protocol_name +
                       "' configured for provider '" + name + "'");
    EmitErr(pike::FormatError(err.error()));
    return 1;
  }

  InputReader reader;
  std::string api_key;
  if (api_key_stdin || !IsStdinTty()) {
    api_key = std::string{TrimAscii(reader.ReadAll())};
  } else {
    auto line = PromptWizardLine(reader, "API key for " + name + " (masked): ",
                                 /*masked=*/true, "Error: aborted login (EOF)");
    if (!line.has_value()) {
      return 1;
    }
    api_key = std::string{TrimAscii(*line)};
  }
  if (api_key.empty()) {
    EmitErr("Error: API key must not be empty");
    return 2;
  }
  auto saved = (*cli_rt)->Runtime().Providers().Login(name, api_key);
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()));
    return 1;
  }
  EmitOut("Saved API key for provider '" + saved->name + "'" +
          (saved->credentials_path.empty()
               ? std::string{}
               : (" in " + saved->credentials_path + " (mode 0600)")));
  return 0;
}

int CmdLogout(std::span<const std::string_view> args) {
  std::string name;
  if (auto rc = ParseSingleNameArgs(args, "logout", nullptr, name)) {
    return *rc;
  }
  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  auto removed = (*cli_rt)->Runtime().Providers().Logout(name);
  if (!removed.has_value()) {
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
  if (auto rc = ParseSingleNameArgs(args, "remove", nullptr, name)) {
    return *rc;
  }
  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  auto removed = (*cli_rt)->Runtime().Providers().Remove(name);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()));
    return 1;
  }
  if (!removed->removed_config && !removed->removed_credential) {
    EmitErr("Error: provider '" + name +
            "' has no saved configuration or stored credentials.");
    return 1;
  }
  std::string summary = "Removed provider '" + name + "'";
  if (removed->removed_config && removed->removed_credential) {
    summary += " (config entry and stored API key)";
  } else if (removed->removed_config) {
    summary += " (config entry)";
  } else {
    summary += " (stored API key)";
  }
  if (removed->is_preset) {
    summary += "; built-in preset remains available as an inactive template";
  }
  summary.push_back('.');
  EmitOut(summary);
  return 0;
}

int CmdTest(std::span<const std::string_view> args) {
  std::string name;
  if (auto rc = ParseSingleNameArgs(args, "test", nullptr, name)) {
    return *rc;
  }
  auto cli_rt = OpenProviderRuntime();
  if (!cli_rt.has_value()) {
    EmitErr(pike::FormatError(cli_rt.error()));
    return 1;
  }
  auto probed = detail::RunTaskSync(
      (*cli_rt)->loop,
      (*cli_rt)->Runtime().Providers().Probe(
          SavedProviderTarget{.name = name, .allow_insecure_http = true},
          ProbeOptions{
              .save_cache = true,
              .connect_timeout = kProbeConnectTimeout,
              .total_timeout = kProbeTotalTimeout,
          }),
      kProbeWaitBudget);
  if (!probed.has_value()) {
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
}  // namespace

int RunProviderCommand(std::span<const std::string_view> args) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    provider_cmd::EmitOut(provider_cmd::kHelpText);
    return 0;
  }
  using Handler = int (*)(std::span<const std::string_view>);
  constexpr std::array<std::pair<std::string_view, Handler>, 6> kSubs = {{
      {"list", provider_cmd::CmdList},
      {"add", provider_cmd::CmdAdd},
      {"login", provider_cmd::CmdLogin},
      {"logout", provider_cmd::CmdLogout},
      {"remove", provider_cmd::CmdRemove},
      {"test", provider_cmd::CmdTest},
  }};
  const std::string_view sub = args[0];
  for (const auto& [name, fn] : kSubs) {
    if (sub == name) {
      return fn(args.subspan(1));
    }
  }
  provider_cmd::EmitErr(
      "Error: unknown 'pike provider' subcommand '" + std::string{sub} +
      "'. Expected list, add, remove, login, logout, or test.");
  return 2;
}

}  // namespace pike::cli
