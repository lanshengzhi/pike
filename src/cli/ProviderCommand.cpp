#include "pike/cli/ProviderCommand.hpp"

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/ProviderManager.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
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

using pike::ai::ProviderProtocol;
using pike::frontend::AddProviderRequest;
using pike::frontend::ProviderAuthMode;
using pike::frontend::ProviderManager;
using pike::frontend::ProviderManagerPaths;
using pike::frontend::ProviderProbeRequest;
using pike::frontend::ProviderProbeResult;

void EmitOut(std::string_view text, std::string* capture) {
  if (capture != nullptr) {
    capture->append(text);
    capture->push_back('\n');
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fputc('\n', stdout);
}

void EmitPrompt(std::string_view text, std::string* capture) {
  if (capture != nullptr) {
    capture->append(text);
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

void EmitErr(std::string_view text, std::string* capture) {
  if (capture != nullptr) {
    capture->append(text);
    capture->push_back('\n');
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool IsEnvVarNonEmpty(const std::string& name) noexcept {
  if (name.empty()) {
    return false;
  }
  const char* raw = std::getenv(name.c_str());
  return raw != nullptr && raw[0] != '\0';
}

bool IsOfflineEnv() {
  const char* raw = std::getenv("PIKE_OFFLINE");
  if (raw == nullptr || *raw == '\0') {
    return false;
  }
  const std::string lower = ToLowerAscii(raw);
  return lower == "1" || lower == "true" || lower == "yes";
}

bool IsStdinTty(const ProviderCommandOptions& options) noexcept {
  if (options.stdin_tty.has_value()) {
    return *options.stdin_tty;
  }
  if (options.stdin_text.has_value()) {
    return false;
  }
  return ::isatty(STDIN_FILENO) != 0;
}

bool IsStdoutTty(const ProviderCommandOptions& options,
                 const std::string* out) noexcept {
  if (options.stdout_tty.has_value()) {
    return *options.stdout_tty;
  }
  if (out != nullptr) {
    return false;
  }
  return ::isatty(STDOUT_FILENO) != 0;
}

// RAII guard disabling terminal echo for masked secret prompts on a TTY.
class ScopedEchoOff {
 public:
  explicit ScopedEchoOff(int fd) noexcept : fd_(fd) {
    if (fd_ >= 0 && ::isatty(fd_) != 0 && ::tcgetattr(fd_, &saved_) == 0) {
      termios next = saved_;
      next.c_lflag &= ~static_cast<tcflag_t>(ECHO);
      if (::tcsetattr(fd_, TCSANOW, &next) == 0) {
        active_ = true;
      }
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
  explicit InputReader(const ProviderCommandOptions& options)
      : use_injected_(options.stdin_text.has_value()),
        injected_(options.stdin_text.value_or("")),
        is_tty_(IsStdinTty(options)) {}

  std::optional<std::string> ReadLine(bool masked) {
    if (use_injected_) {
      if (pos_ >= injected_.size()) {
        return std::nullopt;
      }
      const std::size_t nl = injected_.find('\n', pos_);
      std::string line;
      if (nl == std::string::npos) {
        line = injected_.substr(pos_);
        pos_ = injected_.size();
      } else {
        line = injected_.substr(pos_, nl - pos_);
        pos_ = nl + 1;
      }
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      return line;
    }

    std::optional<ScopedEchoOff> guard;
    if (masked && is_tty_) {
      guard.emplace(STDIN_FILENO);
    }

    std::string line;
    char buf[512];
    bool read_any = false;
    while (std::fgets(buf, sizeof(buf), stdin) != nullptr) {
      read_any = true;
      line.append(buf);
      if (!line.empty() && line.back() == '\n') {
        line.pop_back();
        break;
      }
    }
    if (masked && is_tty_) {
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
    if (use_injected_) {
      std::string rest = injected_.substr(pos_);
      pos_ = injected_.size();
      return rest;
    }
    std::string content;
    char buf[4096];
    while (true) {
      const std::size_t n = std::fread(buf, 1, sizeof(buf), stdin);
      if (n > 0) {
        content.append(buf, n);
      }
      if (n < sizeof(buf)) {
        break;
      }
    }
    return content;
  }

 private:
  bool use_injected_{false};
  std::string injected_{};
  std::size_t pos_{0};
  bool is_tty_{false};
};

std::string HelpText() {
  return "Usage:\n"
         "  pike provider list [--json]\n"
         "  pike provider add                                   (interactive "
         "wizard)\n"
         "  pike provider add <name> [--url <url>] [--protocol <proto>]\n"
         "                    [--api-key-stdin | --api-key-env <VAR> | "
         "--no-auth]\n"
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
         "  Pass secrets via --api-key-stdin, --api-key-env <VAR>, or the "
         "masked prompt.\n";
}

ProviderManager MakeManager(const ProviderCommandOptions& options) {
  return ProviderManager{ProviderManagerPaths{
      .cwd = options.cwd,
      .config_dir = options.config_dir,
      .data_dir = options.data_dir,
      .state_dir = options.state_dir,
  }};
}

std::size_t DisplayWidth(std::string_view text) noexcept {
  std::size_t width = 0;
  for (const char ch : text) {
    const auto b = static_cast<unsigned char>(ch);
    if ((b & 0xC0U) != 0x80U) {
      ++width;
    }
  }
  return width;
}

std::string PadRight(std::string_view text, std::size_t width) {
  std::string out{text};
  const std::size_t w = DisplayWidth(text);
  if (w < width) {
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

void EmitPlaintextKeyRejection(std::string* err) {
  EmitErr(
      "Error: plaintext --api-key is not supported to avoid exposing secrets "
      "in shell history or process listings; use --api-key-stdin, "
      "--api-key-env <VAR>, or the masked interactive prompt.",
      err);
}

std::optional<std::string> TakeOptionValue(
    std::span<const std::string_view> args, std::size_t& i,
    std::string_view flag_name, std::string* err) {
  const std::string_view arg = args[i];
  const std::size_t eq = arg.find('=');
  if (eq != std::string_view::npos) {
    return std::string{arg.substr(eq + 1)};
  }
  if (i + 1 >= args.size()) {
    EmitErr("Error: missing value for " + std::string{flag_name}, err);
    return std::nullopt;
  }
  return std::string{args[++i]};
}

bool MatchesOption(std::string_view arg, std::string_view name) noexcept {
  return arg == name || (arg.size() > name.size() && arg.starts_with(name) &&
                         arg[name.size()] == '=');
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

void PrintProbeSuccess(const ProviderProbeResult& probe, std::string* out) {
  EmitOut("Probed " + probe.endpoint_url + ": HTTP " +
              std::to_string(probe.http_status) + " (" +
              std::to_string(probe.latency_ms) + "ms), " +
              std::to_string(probe.model_count) + " model(s)",
          out);
  if (!probe.sample_model_ids.empty()) {
    EmitOut("  samples: " + JoinStrings(probe.sample_model_ids, ", "), out);
  }
}

void PrintProbeFailure(std::string_view name, const ProviderProbeResult& probe,
                       std::string* err) {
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
  EmitErr(msg, err);
}

int CmdList(std::span<const std::string_view> args,
            const ProviderCommandOptions& options, std::string* out,
            std::string* err) {
  bool json_mode = false;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
    return 2;
  }

  const ProviderManager mgr = MakeManager(options);
  auto listed = mgr.ListProviders();
  if (!listed.has_value()) {
    EmitErr(pike::FormatError(listed.error()), err);
    return 1;
  }

  for (const std::string& w : listed->warnings) {
    EmitErr("Warning: " + w, err);
  }

  if (json_mode) {
    provider_list_wire::ProviderListWire wire{};
    wire.default_model = listed->default_model;
    wire.providers.reserve(listed->providers.size());
    for (const pike::ai::ProviderStatus& st : listed->providers) {
      provider_list_wire::ProviderListItemWire item{
          .name = st.name,
          .protocol = std::string{pike::ai::ProviderProtocolName(st.protocol)},
          .base_url = st.base_url,
          .endpoint_url = st.endpoint_url,
          .is_preset = st.is_preset,
          .configured = st.configured,
          .ready = st.ready,
          .auth_source =
              std::string{pike::ai::ProviderAuthSourceName(st.auth_source)},
          .model_count = st.model_count,
      };
      if (!st.ready && !st.missing_reason.empty()) {
        item.missing_reason = st.missing_reason;
      }
      wire.providers.push_back(std::move(item));
    }
    auto encoded = glz::write_json(wire);
    if (!encoded.has_value()) {
      EmitErr("Error: failed to serialize provider list as JSON", err);
      return 1;
    }
    EmitOut(*encoded, out);
    return 0;
  }

  std::vector<const pike::ai::ProviderStatus*> ready_list;
  std::vector<const pike::ai::ProviderStatus*> inactive_list;
  for (const pike::ai::ProviderStatus& st : listed->providers) {
    if (st.ready) {
      ready_list.push_back(&st);
    } else {
      inactive_list.push_back(&st);
    }
  }

  if (ready_list.empty()) {
    EmitOut(
        "No ready providers configured. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.",
        out);
  } else {
    struct Row {
      std::string provider;
      std::string status;
      std::string protocol;
      std::string auth;
      std::string models;
      std::string endpoint;
    };
    std::vector<Row> rows;
    rows.reserve(ready_list.size());
    for (const auto* st : ready_list) {
      rows.push_back(Row{
          .provider = st->name,
          .status = "ready",
          .protocol = std::string{pike::ai::ProviderProtocolName(st->protocol)},
          .auth =
              std::string{pike::ai::ProviderAuthSourceName(st->auth_source)},
          .models = st->model_count > 0 ? std::to_string(st->model_count)
                                        : std::string{"—"},
          .endpoint = st->base_url,
      });
    }
    const Row hdr{"provider", "status", "protocol",
                  "auth",     "models", "endpoint"};
    std::size_t w0 = DisplayWidth(hdr.provider);
    std::size_t w1 = DisplayWidth(hdr.status);
    std::size_t w2 = DisplayWidth(hdr.protocol);
    std::size_t w3 = DisplayWidth(hdr.auth);
    std::size_t w4 = DisplayWidth(hdr.models);
    for (const Row& r : rows) {
      w0 = std::max(w0, DisplayWidth(r.provider));
      w1 = std::max(w1, DisplayWidth(r.status));
      w2 = std::max(w2, DisplayWidth(r.protocol));
      w3 = std::max(w3, DisplayWidth(r.auth));
      w4 = std::max(w4, DisplayWidth(r.models));
    }
    auto format_row = [&](const Row& r) {
      return PadRight(r.provider, w0) + "  " + PadRight(r.status, w1) + "  " +
             PadRight(r.protocol, w2) + "  " + PadRight(r.auth, w3) + "  " +
             PadRight(r.models, w4) + "  " + r.endpoint;
    };
    EmitOut(format_row(hdr), out);
    for (const Row& r : rows) {
      EmitOut(format_row(r), out);
    }
  }

  if (!inactive_list.empty()) {
    const bool dim_ansi = IsStdoutTty(options, out);
    EmitOut("", out);
    EmitOut("Inactive providers (missing credentials):", out);
    std::size_t w_name = 0;
    std::size_t w_kind = 0;
    std::size_t w_proto = 0;
    for (const auto* st : inactive_list) {
      w_name = std::max(w_name, st->name.size());
      const std::string_view kind = st->is_preset ? "preset" : "configured";
      w_kind = std::max(w_kind, kind.size());
      w_proto = std::max(w_proto,
                         pike::ai::ProviderProtocolName(st->protocol).size());
    }
    for (const auto* st : inactive_list) {
      const std::string_view kind = st->is_preset ? "preset" : "configured";
      const std::string_view auth_name =
          pike::ai::ProviderAuthSourceName(st->auth_source);
      std::string line =
          "  " + PadRight(st->name, w_name) + "  " + PadRight(kind, w_kind) +
          "  " +
          PadRight(pike::ai::ProviderProtocolName(st->protocol), w_proto) +
          "  " + std::string{auth_name} + "  " + st->base_url;
      if (!st->missing_reason.empty()) {
        line += "  (" + st->missing_reason + ")";
      }
      if (dim_ansi) {
        EmitOut("\x1b[2m" + line + "\x1b[0m", out);
      } else {
        EmitOut(line, out);
      }
    }
    EmitOut(
        "Hint: run 'pike provider login <name>' for a preset, or "
        "'pike provider add' to configure a custom gateway.",
        out);
  }
  return 0;
}

struct WizardProviderChoice {
  std::string name{};
  const pike::ai::ProviderPreset* preset{nullptr};
};

int PromptWizardProvider(InputReader& reader, std::string* out,
                         std::string* err, WizardProviderChoice& choice_out) {
  const auto presets = pike::ai::ProviderPresets();
  EmitOut("Select provider preset or custom gateway:", out);
  for (std::size_t i = 0; i < presets.size(); ++i) {
    EmitOut("  " + std::to_string(i + 1) + ") " + std::string{presets[i].name} +
                " (" + std::string{presets[i].default_base_url} + ")",
            out);
  }
  EmitOut("  " + std::to_string(presets.size() + 1) + ") custom gateway", out);
  EmitPrompt("Choice [1-" + std::to_string(presets.size() + 1) +
                 " or provider name]: ",
             out);

  auto choice_line = reader.ReadLine(/*masked=*/false);
  if (!choice_line.has_value()) {
    EmitErr("Error: aborted provider setup (EOF)", err);
    return 1;
  }
  const std::string_view choice = TrimAscii(*choice_line);
  if (const auto idx = ParseOneBasedIndex(choice, presets.size() + 1);
      idx.has_value()) {
    if (*idx <= presets.size()) {
      choice_out.preset = &presets[*idx - 1];
      choice_out.name = std::string{choice_out.preset->name};
    } else {
      EmitPrompt("Custom provider name: ", out);
      auto custom_line = reader.ReadLine(/*masked=*/false);
      if (!custom_line.has_value()) {
        EmitErr("Error: aborted provider setup (EOF)", err);
        return 1;
      }
      choice_out.name = std::string{TrimAscii(*custom_line)};
    }
  } else {
    choice_out.name = std::string{choice};
    choice_out.preset = pike::ai::FindProviderPreset(choice_out.name);
  }
  if (auto st = ProviderManager::ValidateProviderName(choice_out.name);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 2;
  }
  return 0;
}

int PromptWizardUrl(InputReader& reader, const pike::ai::ProviderPreset* preset,
                    std::string* out, std::string* err,
                    pike::frontend::ProviderUrlCheck& url_out,
                    bool& allow_insecure_out) {
  const std::string default_url =
      preset != nullptr ? std::string{preset->default_base_url} : std::string{};
  if (!default_url.empty()) {
    EmitPrompt("Endpoint base URL [" + default_url + "]: ", out);
  } else {
    EmitPrompt("Endpoint base URL (e.g. http://127.0.0.1:4000/v1): ", out);
  }
  auto url_line = reader.ReadLine(/*masked=*/false);
  if (!url_line.has_value()) {
    EmitErr("Error: aborted provider setup (EOF)", err);
    return 1;
  }
  std::string raw_url{TrimAscii(*url_line)};
  if (raw_url.empty()) {
    raw_url = default_url;
  }

  allow_insecure_out = false;
  auto url_check = ProviderManager::ValidateAndNormalizeUrl(
      raw_url, /*allow_insecure_http=*/false);
  if (url_check.has_value()) {
    url_out = std::move(*url_check);
    return 0;
  }

  auto insecure_check = ProviderManager::ValidateAndNormalizeUrl(
      raw_url, /*allow_insecure_http=*/true);
  if (!insecure_check.has_value() || !insecure_check->is_insecure_http) {
    EmitErr(pike::FormatError(url_check.error()), err);
    return 2;
  }

  EmitOut("Warning: '" + insecure_check->normalized_url +
              "' uses unencrypted plaintext http:// over a non-loopback host.",
          out);
  EmitPrompt("Allow insecure plaintext HTTP? [y/N]: ", out);
  auto confirm = reader.ReadLine(/*masked=*/false);
  if (!confirm.has_value() || !IsYesAnswer(*confirm)) {
    EmitErr("Error: aborted insecure HTTP provider setup.", err);
    return 1;
  }
  allow_insecure_out = true;
  url_out = std::move(*insecure_check);
  return 0;
}

int PromptWizardProtocol(InputReader& reader, std::string_view name,
                         std::string_view normalized_url, std::string* out,
                         std::string* err, ProviderProtocol& proto_out) {
  const ProviderProtocol inferred_proto =
      ProviderManager::InferDefaultProtocol(name, normalized_url);
  constexpr std::array<ProviderProtocol, 4> kProtos = {
      ProviderProtocol::kOpenAiChatCompletions,
      ProviderProtocol::kAnthropicMessages,
      ProviderProtocol::kOpenAiResponses,
      ProviderProtocol::kGeminiGenerateContent,
  };
  EmitPrompt("Protocol [" +
                 std::string{pike::ai::ProviderProtocolName(inferred_proto)} +
                 "] (1=openai_chat_completions, 2=anthropic_messages, "
                 "3=openai_responses, 4=gemini_generate_content): ",
             out);
  auto proto_line = reader.ReadLine(/*masked=*/false);
  if (!proto_line.has_value()) {
    EmitErr("Error: aborted provider setup (EOF)", err);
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
  EmitErr("Error: unknown protocol '" + std::string{ptrim} + "'", err);
  return 2;
}

struct WizardAuthChoice {
  ProviderAuthMode mode{ProviderAuthMode::kStoredKey};
  std::string api_key{};
  std::string api_key_env{};
};

int PromptWizardAuth(InputReader& reader, bool is_loopback,
                     const pike::ai::ProviderPreset* preset, std::string* out,
                     std::string* err, WizardAuthChoice& auth_out) {
  if (is_loopback) {
    EmitPrompt(
        "Auth mode [1] (1=no-auth loopback, 2=save API key in 0600 store, "
        "3=env var): ",
        out);
  } else {
    EmitPrompt("Auth mode [1] (1=save API key in 0600 store, 2=env var): ",
               out);
  }
  auto auth_line = reader.ReadLine(/*masked=*/false);
  if (!auth_line.has_value()) {
    EmitErr("Error: aborted provider setup (EOF)", err);
    return 1;
  }
  const std::string_view atrim = TrimAscii(*auth_line);
  if (is_loopback) {
    if (atrim.empty() || atrim == "1" || atrim == "no-auth") {
      auth_out.mode = ProviderAuthMode::kNoAuth;
      return 0;
    }
    if (atrim == "2" || atrim == "key" || atrim == "stored") {
      auth_out.mode = ProviderAuthMode::kStoredKey;
    } else if (atrim == "3" || atrim == "env") {
      auth_out.mode = ProviderAuthMode::kEnvVar;
    } else {
      EmitErr("Error: invalid auth mode selection '" + std::string{atrim} + "'",
              err);
      return 2;
    }
  } else {
    if (atrim.empty() || atrim == "1" || atrim == "key" || atrim == "stored") {
      auth_out.mode = ProviderAuthMode::kStoredKey;
    } else if (atrim == "2" || atrim == "env") {
      auth_out.mode = ProviderAuthMode::kEnvVar;
    } else {
      EmitErr("Error: invalid auth mode selection '" + std::string{atrim} + "'",
              err);
      return 2;
    }
  }

  if (auth_out.mode == ProviderAuthMode::kStoredKey) {
    EmitPrompt("API key (masked): ", out);
    auto key_line = reader.ReadLine(/*masked=*/true);
    if (!key_line.has_value()) {
      EmitErr("Error: aborted provider setup (EOF)", err);
      return 1;
    }
    auth_out.api_key = std::string{TrimAscii(*key_line)};
    if (auth_out.api_key.empty()) {
      EmitErr("Error: API key must not be empty", err);
      return 2;
    }
    return 0;
  }

  const std::string default_env = preset != nullptr
                                      ? std::string{preset->primary_api_key_env}
                                      : std::string{};
  if (!default_env.empty()) {
    EmitPrompt("Environment variable name [" + default_env + "]: ", out);
  } else {
    EmitPrompt("Environment variable name (e.g. MY_GATEWAY_API_KEY): ", out);
  }
  auto env_line = reader.ReadLine(/*masked=*/false);
  if (!env_line.has_value()) {
    EmitErr("Error: aborted provider setup (EOF)", err);
    return 1;
  }
  auth_out.api_key_env = std::string{TrimAscii(*env_line)};
  if (auth_out.api_key_env.empty()) {
    auth_out.api_key_env = default_env;
  }
  if (auto st = ProviderManager::ValidateEnvVarName(auth_out.api_key_env);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 2;
  }
  return 0;
}

std::optional<std::string> PromptWizardDefaultModel(
    InputReader& reader,
    const std::vector<pike::ai::ModelInfo>& discovered_models,
    std::string* out) {
  if (!discovered_models.empty()) {
    const std::size_t shown =
        std::min<std::size_t>(discovered_models.size(), 10);
    EmitOut("Discovered models (choose default or press Enter to skip):", out);
    for (std::size_t i = 0; i < shown; ++i) {
      EmitOut("  " + std::to_string(i + 1) + ") " + discovered_models[i].id,
              out);
    }
    EmitPrompt("Default model [Enter to skip]: ", out);
    if (auto dm_line = reader.ReadLine(/*masked=*/false); dm_line.has_value()) {
      const std::string_view dm_trim = TrimAscii(*dm_line);
      if (!dm_trim.empty()) {
        if (const auto idx = ParseOneBasedIndex(dm_trim, shown);
            idx.has_value()) {
          return discovered_models[*idx - 1].id;
        }
        return std::string{dm_trim};
      }
    }
    return std::nullopt;
  }

  EmitPrompt("Default model ID [Enter to skip]: ", out);
  if (auto dm_line = reader.ReadLine(/*masked=*/false); dm_line.has_value()) {
    if (const std::string_view dm_trim = TrimAscii(*dm_line);
        !dm_trim.empty()) {
      return std::string{dm_trim};
    }
  }
  return std::nullopt;
}

void PrintSavedProviderSummary(const pike::frontend::AddProviderResult& saved,
                               std::string* out) {
  EmitOut("Saved provider '" + saved.name + "' (" +
              std::string{pike::ai::ProviderProtocolName(saved.protocol)} +
              " -> " + saved.base_url + ") to " + saved.config_path,
          out);
  if (saved.credential_saved) {
    EmitOut("Stored API key in " + saved.credentials_path + " (mode 0600)",
            out);
  }
  if (saved.default_model.has_value()) {
    EmitOut("Set default_model = " + *saved.default_model, out);
  }
}

int RunAddWizard(const ProviderCommandOptions& options, std::string* out,
                 std::string* err) {
  if (!IsStdinTty(options) && !options.stdin_text.has_value()) {
    EmitErr(
        "Error: interactive 'pike provider add' requires a TTY. For "
        "non-interactive usage pass:\n"
        "  pike provider add <name> --url <url> [--protocol <proto>] "
        "[--api-key-stdin | --api-key-env <VAR> | --no-auth]",
        err);
    return 2;
  }

  InputReader reader{options};
  const ProviderManager mgr = MakeManager(options);

  WizardProviderChoice provider_choice{};
  if (const int rc = PromptWizardProvider(reader, out, err, provider_choice);
      rc != 0) {
    return rc;
  }

  pike::frontend::ProviderUrlCheck url_check{};
  bool allow_insecure_http = false;
  if (const int rc = PromptWizardUrl(reader, provider_choice.preset, out, err,
                                     url_check, allow_insecure_http);
      rc != 0) {
    return rc;
  }

  ProviderProtocol chosen_proto = ProviderProtocol::kOpenAiChatCompletions;
  if (const int rc = PromptWizardProtocol(reader, provider_choice.name,
                                          url_check.normalized_url, out, err,
                                          chosen_proto);
      rc != 0) {
    return rc;
  }

  WizardAuthChoice auth{};
  if (const int rc = PromptWizardAuth(reader, url_check.is_loopback,
                                      provider_choice.preset, out, err, auth);
      rc != 0) {
    return rc;
  }

  std::vector<pike::ai::ModelInfo> discovered_models;
  const bool env_var_set = auth.mode == ProviderAuthMode::kEnvVar &&
                           IsEnvVarNonEmpty(auth.api_key_env);
  const bool can_probe =
      !IsOfflineEnv() &&
      (auth.mode == ProviderAuthMode::kStoredKey ||
       auth.mode == ProviderAuthMode::kNoAuth || env_var_set);

  if (can_probe) {
    auto probed = mgr.ProbeProvider(
        ProviderProbeRequest{
            .name = provider_choice.name,
            .protocol = chosen_proto,
            .base_url = url_check.normalized_url,
            .api_key_env = auth.api_key_env,
            .api_key = auth.api_key,
            .allow_insecure_http = allow_insecure_http,
            .save_cache = true,
        },
        options.external_loop);
    if (!probed.has_value()) {
      EmitErr(pike::FormatError(probed.error()), err);
      return 1;
    }
    if (probed->ok) {
      PrintProbeSuccess(*probed, out);
      discovered_models = std::move(probed->models);
    } else {
      PrintProbeFailure(provider_choice.name, *probed, err);
      EmitPrompt("Save provider configuration anyway? [y/N]: ", out);
      auto save_anyway = reader.ReadLine(/*masked=*/false);
      if (!save_anyway.has_value() || !IsYesAnswer(*save_anyway)) {
        EmitErr(
            "Aborted without saving provider '" + provider_choice.name + "'.",
            err);
        return 1;
      }
    }
  }

  const std::optional<std::string> default_model =
      PromptWizardDefaultModel(reader, discovered_models, out);

  auto saved = mgr.AddProvider(AddProviderRequest{
      .name = provider_choice.name,
      .base_url = url_check.normalized_url,
      .protocol = chosen_proto,
      .auth_mode = auth.mode,
      .api_key = auth.api_key,
      .api_key_env = auth.api_key_env,
      .allow_insecure_http = allow_insecure_http,
      .default_model = default_model,
  });
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()), err);
    return 1;
  }

  PrintSavedProviderSummary(*saved, out);
  return 0;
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
  bool skip_probe{false};
  std::optional<std::string> default_model{};
};

bool ParseAddFlags(std::span<const std::string_view> args, ParsedAddFlags& out,
                   std::string* err) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-h" || arg == "--help") {
      out.help_requested = true;
      return true;
    }
    if (MatchesOption(arg, "--api-key")) {
      EmitPlaintextKeyRejection(err);
      return false;
    }
    if (MatchesOption(arg, "--url")) {
      auto v = TakeOptionValue(args, i, "--url", err);
      if (!v.has_value()) {
        return false;
      }
      out.url = std::move(*v);
      continue;
    }
    if (MatchesOption(arg, "--protocol")) {
      auto v = TakeOptionValue(args, i, "--protocol", err);
      if (!v.has_value()) {
        return false;
      }
      auto parsed = pike::ai::ParseProviderProtocol(*v);
      if (!parsed.has_value()) {
        EmitErr("Error: unknown protocol '" + *v +
                    "'; expected openai_chat_completions, anthropic_messages, "
                    "openai_responses, or gemini_generate_content",
                err);
        return false;
      }
      out.protocol = parsed;
      continue;
    }
    if (arg == "--api-key-stdin") {
      out.api_key_stdin = true;
      continue;
    }
    if (MatchesOption(arg, "--api-key-env")) {
      auto v = TakeOptionValue(args, i, "--api-key-env", err);
      if (!v.has_value()) {
        return false;
      }
      out.api_key_env = std::move(*v);
      continue;
    }
    if (arg == "--no-auth") {
      out.no_auth = true;
      continue;
    }
    if (arg == "--allow-insecure-http") {
      out.allow_insecure_http = true;
      continue;
    }
    if (arg == "--skip-probe") {
      out.skip_probe = true;
      continue;
    }
    if (MatchesOption(arg, "--default-model")) {
      auto v = TakeOptionValue(args, i, "--default-model", err);
      if (!v.has_value()) {
        return false;
      }
      out.default_model = std::move(*v);
      continue;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return false;
    }
    if (out.name.empty()) {
      out.name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected positional argument '" + std::string{arg} + "'",
            err);
    return false;
  }
  return true;
}

int CmdAdd(std::span<const std::string_view> args,
           const ProviderCommandOptions& options, std::string* out,
           std::string* err) {
  if (args.empty()) {
    return RunAddWizard(options, out, err);
  }

  ParsedAddFlags flags{};
  if (!ParseAddFlags(args, flags, err)) {
    return 2;
  }
  if (flags.help_requested) {
    EmitOut(HelpText(), out);
    return 0;
  }
  if (flags.name.empty()) {
    EmitErr("Error: pike provider add requires a provider <name>", err);
    return 2;
  }
  if (auto st = ProviderManager::ValidateProviderName(flags.name);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 2;
  }

  const int auth_flags = (flags.api_key_stdin ? 1 : 0) +
                         (flags.api_key_env.has_value() ? 1 : 0) +
                         (flags.no_auth ? 1 : 0);
  if (auth_flags > 1) {
    EmitErr(
        "Error: --api-key-stdin, --api-key-env, and --no-auth are mutually "
        "exclusive",
        err);
    return 2;
  }

  const pike::ai::ProviderPreset* preset =
      pike::ai::FindProviderPreset(flags.name);
  if (flags.url.empty()) {
    if (preset != nullptr && !preset->default_base_url.empty()) {
      flags.url = std::string{preset->default_base_url};
    } else {
      EmitErr("Error: --url <url> is required for custom provider '" +
                  flags.name + "'",
              err);
      return 2;
    }
  }

  auto url_check = ProviderManager::ValidateAndNormalizeUrl(
      flags.url, flags.allow_insecure_http);
  if (!url_check.has_value()) {
    EmitErr(pike::FormatError(url_check.error()), err);
    return 2;
  }

  const ProviderProtocol resolved_protocol =
      flags.protocol.value_or(ProviderManager::InferDefaultProtocol(
          flags.name, url_check->normalized_url));

  ProviderAuthMode auth_mode = ProviderAuthMode::kNoAuth;
  std::string api_key;
  std::string resolved_env;

  if (flags.api_key_stdin) {
    auth_mode = ProviderAuthMode::kStoredKey;
    InputReader reader{options};
    api_key = std::string{TrimAscii(reader.ReadAll())};
    if (api_key.empty()) {
      EmitErr("Error: --api-key-stdin received an empty API key on stdin", err);
      return 2;
    }
  } else if (flags.api_key_env.has_value()) {
    auth_mode = ProviderAuthMode::kEnvVar;
    resolved_env = std::string{TrimAscii(*flags.api_key_env)};
    if (auto st = ProviderManager::ValidateEnvVarName(resolved_env);
        !st.has_value()) {
      EmitErr(pike::FormatError(st.error()), err);
      return 2;
    }
  } else if (flags.no_auth) {
    auth_mode = ProviderAuthMode::kNoAuth;
    if (!url_check->is_loopback) {
      EmitErr(
          "Error: --no-auth is only supported for loopback endpoints "
          "(localhost, 127.0.0.1, [::1]); use --api-key-stdin or "
          "--api-key-env <VAR> for remote endpoints.",
          err);
      return 2;
    }
  } else if (url_check->is_loopback) {
    auth_mode = ProviderAuthMode::kNoAuth;
  } else {
    EmitErr("Error: non-loopback provider '" + flags.name +
                "' requires --api-key-stdin or --api-key-env <VAR>",
            err);
    return 2;
  }

  const ProviderManager mgr = MakeManager(options);
  const bool env_var_set =
      auth_mode == ProviderAuthMode::kEnvVar && IsEnvVarNonEmpty(resolved_env);
  const bool should_probe =
      !flags.skip_probe && !IsOfflineEnv() &&
      (auth_mode == ProviderAuthMode::kStoredKey ||
       auth_mode == ProviderAuthMode::kNoAuth || env_var_set);

  if (should_probe) {
    auto probed = mgr.ProbeProvider(
        ProviderProbeRequest{
            .name = flags.name,
            .protocol = resolved_protocol,
            .base_url = url_check->normalized_url,
            .api_key_env = resolved_env,
            .api_key = api_key,
            .allow_insecure_http = flags.allow_insecure_http,
            .save_cache = true,
        },
        options.external_loop);
    if (!probed.has_value()) {
      EmitErr(pike::FormatError(probed.error()), err);
      return 1;
    }
    if (!probed->ok) {
      PrintProbeFailure(flags.name, *probed, err);
      return 1;
    }
    PrintProbeSuccess(*probed, out);
  } else if (auth_mode == ProviderAuthMode::kEnvVar && !env_var_set &&
             !flags.skip_probe && !IsOfflineEnv()) {
    EmitOut("Note: skipped live /models probe because environment variable '" +
                resolved_env + "' is not currently set.",
            out);
  }

  auto saved = mgr.AddProvider(AddProviderRequest{
      .name = flags.name,
      .base_url = url_check->normalized_url,
      .protocol = resolved_protocol,
      .auth_mode = auth_mode,
      .api_key = api_key,
      .api_key_env = resolved_env,
      .allow_insecure_http = flags.allow_insecure_http,
      .default_model = flags.default_model,
  });
  if (!saved.has_value()) {
    EmitErr(pike::FormatError(saved.error()), err);
    return 1;
  }

  PrintSavedProviderSummary(*saved, out);
  return 0;
}

int CmdLogin(std::span<const std::string_view> args,
             const ProviderCommandOptions& options, std::string* out,
             std::string* err) {
  std::string name;
  bool api_key_stdin = false;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (MatchesOption(arg, "--api-key")) {
      EmitPlaintextKeyRejection(err);
      return 2;
    }
    if (arg == "--api-key-stdin") {
      api_key_stdin = true;
      continue;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return 2;
    }
    if (name.empty()) {
      name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
    return 2;
  }

  if (name.empty()) {
    EmitErr("Error: pike provider login requires a provider <name>", err);
    return 2;
  }
  const ProviderManager mgr = MakeManager(options);
  if (auto probe_check = mgr.BuildProbeRequestForProvider(name);
      !probe_check.has_value()) {
    EmitErr(pike::FormatError(probe_check.error()), err);
    return 1;
  }

  InputReader reader{options};
  std::string api_key;
  if (api_key_stdin || !IsStdinTty(options)) {
    api_key = std::string{TrimAscii(reader.ReadAll())};
  } else {
    EmitPrompt("API key for " + name + " (masked): ", out);
    auto line = reader.ReadLine(/*masked=*/true);
    if (!line.has_value()) {
      EmitErr("Error: aborted login (EOF)", err);
      return 1;
    }
    api_key = std::string{TrimAscii(*line)};
  }
  if (api_key.empty()) {
    EmitErr("Error: API key must not be empty", err);
    return 2;
  }

  if (const pike::Status st = mgr.LoginProvider(name, api_key);
      !st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 1;
  }

  std::string creds_path;
  if (auto data_dir = pike::config::ResolveDataDir(options.data_dir);
      data_dir.has_value()) {
    creds_path = pike::config::ProviderCredentialsPath(*data_dir);
  }
  EmitOut("Saved API key for provider '" + name + "'" +
              (creds_path.empty() ? std::string{}
                                  : (" in " + creds_path + " (mode 0600)")),
          out);
  return 0;
}

int CmdLogout(std::span<const std::string_view> args,
              const ProviderCommandOptions& options, std::string* out,
              std::string* err) {
  std::string name;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return 2;
    }
    if (name.empty()) {
      name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
    return 2;
  }
  if (name.empty()) {
    EmitErr("Error: pike provider logout requires a provider <name>", err);
    return 2;
  }

  const ProviderManager mgr = MakeManager(options);
  auto removed = mgr.LogoutProvider(name);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  if (*removed) {
    EmitOut("Removed stored API key for provider '" + name + "'.", out);
  } else {
    EmitOut("No stored API key found for provider '" + name + "'.", out);
  }
  return 0;
}

int CmdRemove(std::span<const std::string_view> args,
              const ProviderCommandOptions& options, std::string* out,
              std::string* err) {
  std::string name;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return 2;
    }
    if (name.empty()) {
      name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
    return 2;
  }
  if (name.empty()) {
    EmitErr("Error: pike provider remove requires a provider <name>", err);
    return 2;
  }

  const ProviderManager mgr = MakeManager(options);
  auto removed = mgr.RemoveProvider(name);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  if (!removed->removed_config && !removed->removed_credential) {
    EmitErr("Error: provider '" + name +
                "' has no saved configuration or stored credentials.",
            err);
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
  EmitOut(summary, out);
  return 0;
}

int CmdTest(std::span<const std::string_view> args,
            const ProviderCommandOptions& options, std::string* out,
            std::string* err) {
  std::string name;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return 2;
    }
    if (name.empty()) {
      name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
    return 2;
  }
  if (name.empty()) {
    EmitErr("Error: pike provider test requires a provider <name>", err);
    return 2;
  }

  const ProviderManager mgr = MakeManager(options);
  auto probed = mgr.TestProvider(name, options.external_loop);
  if (!probed.has_value()) {
    EmitErr(pike::FormatError(probed.error()), err);
    return 1;
  }
  if (!probed->ok) {
    PrintProbeFailure(name, *probed, err);
    return 1;
  }

  EmitOut("Provider '" + probed->provider + "' OK", out);
  EmitOut("  endpoint: " + probed->endpoint_url, out);
  EmitOut("  http_status: " + std::to_string(probed->http_status), out);
  EmitOut("  latency: " + std::to_string(probed->latency_ms) + "ms", out);
  EmitOut("  models: " + std::to_string(probed->model_count), out);
  if (!probed->sample_model_ids.empty()) {
    EmitOut("  samples: " + JoinStrings(probed->sample_model_ids, ", "), out);
  }
  if (!probed->cache_warning.empty()) {
    EmitErr("Warning: " + probed->cache_warning, err);
  }
  return 0;
}

}  // namespace

int RunProviderCommand(std::span<const std::string_view> args,
                       const ProviderCommandOptions& options,
                       std::string* output_capture,
                       std::string* error_capture) {
  if (args.empty() || args[0] == "-h" || args[0] == "--help") {
    EmitOut(HelpText(), output_capture);
    return 0;
  }

  const std::string_view sub = args[0];
  const auto rest = args.subspan(1);
  if (sub == "list") {
    return CmdList(rest, options, output_capture, error_capture);
  }
  if (sub == "add") {
    return CmdAdd(rest, options, output_capture, error_capture);
  }
  if (sub == "login") {
    return CmdLogin(rest, options, output_capture, error_capture);
  }
  if (sub == "logout") {
    return CmdLogout(rest, options, output_capture, error_capture);
  }
  if (sub == "remove") {
    return CmdRemove(rest, options, output_capture, error_capture);
  }
  if (sub == "test") {
    return CmdTest(rest, options, output_capture, error_capture);
  }

  EmitErr("Error: unknown 'pike provider' subcommand '" + std::string{sub} +
              "'. Expected list, add, remove, login, logout, or test.",
          error_capture);
  return 2;
}

}  // namespace pike::cli
