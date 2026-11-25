#include "McpToolSource.hpp"

#include "ToolSearchRanker.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::size_t kMaxMcpToolNameLength = 64;
constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

constexpr std::array<std::uint32_t, 64> kSha256K{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

constexpr std::uint32_t RotateRight(std::uint32_t value,
                                    std::uint32_t bits) noexcept {
  return (value >> bits) | (value << (32U - bits));
}

std::string Sha256Hex8(std::string_view input) {
  std::array<std::uint32_t, 8> state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                     0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                     0x1f83d9abU, 0x5be0cd19U};
  std::vector<std::uint8_t> message(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    message[i] = static_cast<std::uint8_t>(input[i]);
  }
  const std::uint64_t bit_length =
      static_cast<std::uint64_t>(message.size()) * 8U;
  message.push_back(0x80U);
  while ((message.size() % 64U) != 56U) {
    message.push_back(0U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<std::uint8_t>((bit_length >> shift) & 0xffU));
  }
  for (std::size_t offset = 0; offset < message.size(); offset += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t i = 0; i < 16U; ++i) {
      const std::size_t base = offset + i * 4U;
      words[i] = (static_cast<std::uint32_t>(message[base]) << 24U) |
                 (static_cast<std::uint32_t>(message[base + 1]) << 16U) |
                 (static_cast<std::uint32_t>(message[base + 2]) << 8U) |
                 static_cast<std::uint32_t>(message[base + 3]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 = RotateRight(words[i - 15U], 7U) ^
                               RotateRight(words[i - 15U], 18U) ^
                               (words[i - 15U] >> 3U);
      const std::uint32_t s1 = RotateRight(words[i - 2U], 17U) ^
                               RotateRight(words[i - 2U], 19U) ^
                               (words[i - 2U] >> 10U);
      words[i] = words[i - 16U] + s0 + words[i - 7U] + s1;
    }
    std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (std::size_t i = 0; i < 64U; ++i) {
      const std::uint32_t s1 =
          RotateRight(e, 6U) ^ RotateRight(e, 11U) ^ RotateRight(e, 25U);
      const std::uint32_t choice = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + choice + kSha256K[i] + words[i];
      const std::uint32_t s0 =
          RotateRight(a, 2U) ^ RotateRight(a, 13U) ^ RotateRight(a, 22U);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(8);
  const std::uint32_t w = state[0];
  for (int shift = 28; shift >= 0; shift -= 4) {
    out.push_back(kHex[(w >> static_cast<unsigned int>(shift)) & 0x0fU]);
  }
  return out;
}

std::string SanitizeIdentifierChars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  return out;
}

std::string Trim(std::string_view s) {
  std::size_t start = 0;
  while (start < s.size() &&
         std::isspace(static_cast<unsigned char>(s[start]))) {
    ++start;
  }
  std::size_t end = s.size();
  while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  return std::string{s.substr(start, end - start)};
}

std::string JsonString(std::string_view value) {
  std::string out;
  (void)glz::write_json(value, out);
  return out;
}

Result<glz::generic> ParseObjectArgs(std::string_view arguments_json) {
  if (arguments_json.empty()) {
    glz::generic obj{};
    obj = glz::generic::object_t{};
    return obj;
  }
  glz::generic doc{};
  if (const auto ec = glz::read<kReadOpts>(doc, arguments_json); ec) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "invalid arguments JSON: " + glz::format_error(ec, arguments_json));
  }
  if (!doc.is_object()) {
    return Fail(ErrorCode::kInvalidArgument, "arguments must be a JSON object");
  }
  return doc;
}

std::string OptionalStringArg(const glz::generic& obj, std::string_view key) {
  const auto& fields = obj.get_object();
  const auto it = fields.find(key);
  if (it == fields.end() || !it->second.is_string()) {
    return {};
  }
  return it->second.get<std::string>();
}

McpToolSource* FindResourceSource(const std::vector<McpToolSource*>& sources,
                                  std::string_view server_name) {
  for (McpToolSource* source : sources) {
    if (source != nullptr && source->Running() &&
        source->ServerName() == server_name) {
      return source;
    }
  }
  return nullptr;
}

}  // namespace

std::string McpNamespace(std::string_view server) {
  return "mcp__" + SanitizeIdentifierChars(server);
}

std::string McpServerSummary(std::string_view description,
                             std::string_view instructions) {
  std::string text = Trim(description);
  if (text.empty()) {
    text = Trim(instructions);
  }
  if (text.empty()) {
    return {};
  }
  const std::size_t nl = text.find('\n');
  if (nl != std::string::npos) {
    text.resize(nl);
  }
  return Trim(text);
}

std::string McpQualifiedToolName(
    std::string_view server, std::string_view tool,
    const std::function<bool(std::string_view)>& is_taken) {
  std::string raw = "mcp__";
  raw.append(server);
  raw.append("__");
  raw.append(tool);
  const std::string sanitized = SanitizeIdentifierChars(raw);
  const bool taken = is_taken && is_taken(sanitized);
  if (sanitized.size() <= kMaxMcpToolNameLength && !taken) {
    return sanitized;
  }
  std::string key;
  key.reserve(server.size() + 1 + tool.size());
  key.append(server);
  key.push_back('\0');
  key.append(tool);
  const std::string hash = Sha256Hex8(key);
  const std::size_t prefix_len =
      std::min(sanitized.size(), kMaxMcpToolNameLength - hash.size() - 1);
  return sanitized.substr(0, prefix_len) + "_" + hash;
}

ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name) {
  // Exact match takes precedence over wildcard patterns.
  for (const auto& [pattern, exposure] : tool_exposure) {
    if (pattern.find('*') == std::string::npos && pattern == raw_tool_name) {
      return exposure;
    }
  }
  for (const auto& [pattern, exposure] : tool_exposure) {
    if (pattern.find('*') != std::string::npos &&
        detail::MatchesToolPattern(pattern, raw_tool_name)) {
      return exposure;
    }
  }
  return server_exposure;
}

namespace {

Result<DynamicToolResult> TranslateMcpCallResult(
    const std::string& server_name, const std::string& tool_name,
    McpResult<McpCallResult> result) {
  if (!result.has_value()) {
    return std::unexpected(result.error().ToError());
  }
  if (result->is_error) {
    std::string message =
        "MCP tool '" + server_name + "__" + tool_name + "' reported an error";
    if (!result->content_text.empty()) {
      message += ": ";
      message += result->content_text;
    }
    return std::unexpected(
        MakeError(ErrorCode::kToolExecutionFailed, std::move(message)));
  }
  DynamicToolResult out;
  if (!result->content_text.empty()) {
    out.content = std::move(result->content_text);
  } else if (!result->structured_json.empty()) {
    out.content = result->structured_json;
  }
  out.content_blocks = std::move(result->content_blocks);
  if (!result->result_without_meta_json.empty()) {
    out.structured_json = std::move(result->result_without_meta_json);
  } else if (!result->structured_json.empty()) {
    out.structured_json = std::move(result->structured_json);
  }
  return out;
}

Result<std::vector<McpToolSource*>> CollectResourceTargets(
    const std::vector<McpToolSource*>& sources, const std::string& server) {
  std::vector<McpToolSource*> targets;
  if (!server.empty()) {
    McpToolSource* src = FindResourceSource(sources, server);
    if (src == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + server +
                      "' is not connected or does not expose resources");
    }
    targets.push_back(src);
    return targets;
  }
  for (McpToolSource* src : sources) {
    if (src != nullptr && src->Running() && src->HasResources()) {
      targets.push_back(src);
    }
  }
  return targets;
}

void AppendResourceItemJsonAndText(const std::string& srv,
                                   const McpResourceDescriptor& r,
                                   std::string& json, std::string& text) {
  json += R"({"server":)" + JsonString(srv) + R"(,"uri":)" + JsonString(r.uri);
  if (!r.name.empty()) {
    json += R"(,"name":)" + JsonString(r.name);
  }
  if (!r.title.empty()) {
    json += R"(,"title":)" + JsonString(r.title);
  }
  if (!r.description.empty()) {
    json += R"(,"description":)" + JsonString(r.description);
  }
  if (!r.mime_type.empty()) {
    json += R"(,"mimeType":)" + JsonString(r.mime_type);
  }
  if (r.size.has_value()) {
    json += R"(,"size":)" + std::to_string(*r.size);
  }
  json.push_back('}');

  text += srv + ": " + r.uri;
  if (!r.name.empty()) {
    text += " (" + r.name + ")";
  }
  if (!r.mime_type.empty()) {
    text += " [" + r.mime_type + "]";
  }
  if (!r.description.empty()) {
    text += " — " + r.description;
  }
}

void AppendTemplateItemJsonAndText(const std::string& srv,
                                   const McpResourceTemplateDescriptor& t,
                                   std::string& json, std::string& text) {
  json += R"({"server":)" + JsonString(srv) + R"(,"uriTemplate":)" +
          JsonString(t.uri_template);
  if (!t.name.empty()) {
    json += R"(,"name":)" + JsonString(t.name);
  }
  if (!t.title.empty()) {
    json += R"(,"title":)" + JsonString(t.title);
  }
  if (!t.description.empty()) {
    json += R"(,"description":)" + JsonString(t.description);
  }
  if (!t.mime_type.empty()) {
    json += R"(,"mimeType":)" + JsonString(t.mime_type);
  }
  json.push_back('}');

  text += srv + ": " + t.uri_template;
  if (!t.name.empty()) {
    text += " (" + t.name + ")";
  }
  if (!t.description.empty()) {
    text += " — " + t.description;
  }
}

struct ResourceListState {
  std::size_t remaining{0};
  bool cancelled{false};
  bool finished{false};
  std::vector<std::pair<std::string, McpResourceDescriptor>> items{};
  std::string next_cursor{};
  std::vector<std::string> errors{};
  std::vector<pike::AsyncOp> ops{};
  DynamicTool::CompletionCallback cb{};
  // Spans the per-server fan-out; completed after `cb` runs.
  pike::EventLoop* loop{nullptr};
  pike::OpId outer_op{0};

  void CompleteIfDone() {
    if (finished || remaining > 0) {
      return;
    }
    finished = true;
    std::string json = R"({"resources":[)";
    std::string text;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0) {
        json.push_back(',');
        text.push_back('\n');
      }
      AppendResourceItemJsonAndText(items[i].first, items[i].second, json,
                                    text);
    }
    json += "]";
    if (!next_cursor.empty()) {
      json += R"(,"nextCursor":)" + JsonString(next_cursor);
    }
    json.push_back('}');
    if (text.empty()) {
      text = "No MCP resources found.";
    } else if (!next_cursor.empty()) {
      text += "\n\nNext cursor: " + next_cursor;
    }
    for (const std::string& e : errors) {
      text += "\n[error] " + e;
    }
    if (auto done = std::move(cb)) {
      done(DynamicToolResult{
          .content = std::move(text),
          .structured_json = std::move(json),
      });
    }
    loop->Complete(outer_op);
  }
};

struct TemplateListState {
  std::size_t remaining{0};
  bool cancelled{false};
  bool finished{false};
  std::vector<std::pair<std::string, McpResourceTemplateDescriptor>> items{};
  std::string next_cursor{};
  std::vector<std::string> errors{};
  std::vector<pike::AsyncOp> ops{};
  DynamicTool::CompletionCallback cb{};
  // Spans the per-server fan-out; completed after `cb` runs.
  pike::EventLoop* loop{nullptr};
  pike::OpId outer_op{0};

  void CompleteIfDone() {
    if (finished || remaining > 0) {
      return;
    }
    finished = true;
    std::string json = R"({"resourceTemplates":[)";
    std::string text;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0) {
        json.push_back(',');
        text.push_back('\n');
      }
      AppendTemplateItemJsonAndText(items[i].first, items[i].second, json,
                                    text);
    }
    json += "]";
    if (!next_cursor.empty()) {
      json += R"(,"nextCursor":)" + JsonString(next_cursor);
    }
    json.push_back('}');
    if (text.empty()) {
      text = "No MCP resource templates found.";
    } else if (!next_cursor.empty()) {
      text += "\n\nNext cursor: " + next_cursor;
    }
    for (const std::string& e : errors) {
      text += "\n[error] " + e;
    }
    if (auto done = std::move(cb)) {
      done(DynamicToolResult{
          .content = std::move(text),
          .structured_json = std::move(json),
      });
    }
    loop->Complete(outer_op);
  }
};

template <typename StateT>
pike::AsyncOp MakeCancelableListOp(std::shared_ptr<StateT> state) {
  const pike::OpId outer_op = state->outer_op;
  if (state->finished) {
    return pike::AsyncOp{.op = outer_op};
  }
  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [state = std::move(state)]() {
            if (state->finished || state->cancelled) {
              return;
            }
            state->cancelled = true;
            state->finished = true;
            for (pike::AsyncOp& op : state->ops) {
              if (op.cancel) {
                op.cancel();
              }
            }
            if (auto done = std::move(state->cb)) {
              done(Fail(ErrorCode::kCancelled, "Operation aborted"));
            }
            state->loop->Complete(state->outer_op);
          },
  };
}

pike::AsyncOp StartListResourcesTool(
    pike::EventLoop& loop, const std::vector<McpToolSource*>& sources,
    const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto parsed = ParseObjectArgs(request.arguments);
  if (!parsed.has_value()) {
    on_complete(std::unexpected(parsed.error()));
    return {};
  }
  const std::string server = OptionalStringArg(*parsed, "server");
  const std::string cursor = OptionalStringArg(*parsed, "cursor");

  auto targets = CollectResourceTargets(sources, server);
  if (!targets.has_value()) {
    on_complete(std::unexpected(targets.error()));
    return {};
  }
  if (targets->empty()) {
    on_complete(DynamicToolResult{
        .content = "No MCP resources found.",
        .structured_json = R"({"resources":[]})",
    });
    return {};
  }

  auto state = std::make_shared<ResourceListState>();
  state->remaining = targets->size();
  state->cb = std::move(on_complete);
  state->loop = &loop;
  state->outer_op = loop.CreateOp();

  const bool single_server = targets->size() == 1;
  for (McpToolSource* src : *targets) {
    std::string srv = src->ServerName();
    pike::AsyncOp op = src->StartListResources(
        single_server ? cursor : std::string_view{},
        [state, srv, single_server](McpResult<McpResourcesPage> page) {
          if (state->cancelled) {
            return;
          }
          if (!page.has_value()) {
            state->errors.push_back(page.error().ToError().message);
          } else {
            for (McpResourceDescriptor& r : page->resources) {
              if (!IsMcpUiResource(r.uri, r.mime_type)) {
                state->items.emplace_back(srv, std::move(r));
              }
            }
            if (single_server && !page->next_cursor.empty()) {
              state->next_cursor = std::move(page->next_cursor);
            }
          }
          --state->remaining;
          state->CompleteIfDone();
        });
    state->ops.push_back(std::move(op));
  }
  return MakeCancelableListOp(std::move(state));
}

pike::AsyncOp StartListResourceTemplatesTool(
    pike::EventLoop& loop, const std::vector<McpToolSource*>& sources,
    const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto parsed = ParseObjectArgs(request.arguments);
  if (!parsed.has_value()) {
    on_complete(std::unexpected(parsed.error()));
    return {};
  }
  const std::string server = OptionalStringArg(*parsed, "server");
  const std::string cursor = OptionalStringArg(*parsed, "cursor");

  auto targets = CollectResourceTargets(sources, server);
  if (!targets.has_value()) {
    on_complete(std::unexpected(targets.error()));
    return {};
  }
  if (targets->empty()) {
    on_complete(DynamicToolResult{
        .content = "No MCP resource templates found.",
        .structured_json = R"({"resourceTemplates":[]})",
    });
    return {};
  }

  auto state = std::make_shared<TemplateListState>();
  state->remaining = targets->size();
  state->cb = std::move(on_complete);
  state->loop = &loop;
  state->outer_op = loop.CreateOp();

  const bool single_server = targets->size() == 1;
  for (McpToolSource* src : *targets) {
    std::string srv = src->ServerName();
    pike::AsyncOp op = src->StartListResourceTemplates(
        single_server ? cursor : std::string_view{},
        [state, srv, single_server](McpResult<McpResourceTemplatesPage> page) {
          if (state->cancelled) {
            return;
          }
          if (!page.has_value()) {
            state->errors.push_back(page.error().ToError().message);
          } else {
            for (McpResourceTemplateDescriptor& t : page->templates) {
              if (!IsMcpUiResource(t.uri_template, t.mime_type)) {
                state->items.emplace_back(srv, std::move(t));
              }
            }
            if (single_server && !page->next_cursor.empty()) {
              state->next_cursor = std::move(page->next_cursor);
            }
          }
          --state->remaining;
          state->CompleteIfDone();
        });
    state->ops.push_back(std::move(op));
  }
  return MakeCancelableListOp(std::move(state));
}

DynamicToolResult FormatReadResourceResult(const McpReadResourceResult& res) {
  DynamicToolResult out;
  std::string json = R"({"contents":[)";
  bool first_json = true;
  for (const McpResourceContent& item : res.contents) {
    if (IsMcpUiResource(item.uri, item.mime_type)) {
      continue;
    }
    if (!first_json) {
      json.push_back(',');
    }
    first_json = false;
    json += R"({"uri":)" + JsonString(item.uri);
    if (!item.mime_type.empty()) {
      json += R"(,"mimeType":)" + JsonString(item.mime_type);
    }
    if (item.is_blob) {
      json += R"(,"blob":)" + JsonString(item.blob);
      if (item.mime_type.starts_with("image/")) {
        out.content_blocks.push_back(pike::ai::ImageBlock{
            .data = item.blob,
            .mime_type = item.mime_type,
        });
      } else {
        if (!out.content.empty()) out.content.push_back('\n');
        out.content += "[binary resource " + item.uri + " (" +
                       (item.mime_type.empty() ? "application/octet-stream"
                                               : item.mime_type) +
                       ", " + std::to_string(item.blob.size()) +
                       " base64 chars)]";
      }
    } else {
      json += R"(,"text":)" + JsonString(item.text);
      if (!out.content.empty()) out.content.push_back('\n');
      out.content += item.text;
      out.content_blocks.push_back(pike::ai::TextBlock{.text = item.text});
    }
    json.push_back('}');
  }
  json += "]}";
  out.structured_json = std::move(json);
  return out;
}

pike::AsyncOp StartReadResourceTool(
    const std::vector<McpToolSource*>& sources, const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto parsed = ParseObjectArgs(request.arguments);
  if (!parsed.has_value()) {
    on_complete(std::unexpected(parsed.error()));
    return {};
  }
  const std::string server = OptionalStringArg(*parsed, "server");
  const std::string uri = OptionalStringArg(*parsed, "uri");
  if (server.empty() || uri.empty()) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "read_mcp_resource requires both 'server' and 'uri'"));
    return {};
  }
  if (IsMcpUiResource(uri)) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "UI resources (ui://) are not readable by tools"));
    return {};
  }
  McpToolSource* src = FindResourceSource(sources, server);
  if (src == nullptr) {
    on_complete(Fail(ErrorCode::kNotFound,
                     "MCP server '" + server +
                         "' is not connected or does not expose resources"));
    return {};
  }
  pike::AsyncOp op = src->StartReadResource(
      uri, [cb = std::move(on_complete)](
               McpResult<McpReadResourceResult> res) mutable {
        if (!cb) {
          return;
        }
        if (!res.has_value()) {
          cb(std::unexpected(res.error().ToError()));
          return;
        }
        cb(FormatReadResourceResult(*res));
      });
  return pike::AsyncOp{.op = op.op, .cancel = std::move(op.cancel)};
}

}  // namespace

Status RegisterMcpTools(ToolPipeline& pipeline, McpToolSource& source,
                        const McpToolRegistrationOptions& options) {
  if (!source.Running()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot register tools from a stopped MCP server '" +
                    source.ServerName() + "'");
  }
  const std::string& server = source.ServerName();
  const std::string ns = McpNamespace(server);
  std::vector<std::string> names;
  names.reserve(source.Tools().size());
  std::unordered_set<std::string> batch_names;
  for (const McpToolDescriptor& tool : source.Tools()) {
    // Only hash-disambiguate collisions within the same server's sanitized
    // names (e.g. a-b vs a_b); conflicts with already-registered pipeline tools
    // remain an explicit kAlreadyExists error.
    std::string qualified = McpQualifiedToolName(
        server, tool.name, [&batch_names](std::string_view candidate) {
          return batch_names.contains(std::string{candidate});
        });
    if (pipeline.HasTool(qualified)) {
      return Fail(
          ErrorCode::kAlreadyExists,
          "MCP tool '" + qualified + "' conflicts with an existing tool");
    }
    batch_names.insert(qualified);
    names.push_back(std::move(qualified));
  }

  for (std::size_t index = 0; index < source.Tools().size(); ++index) {
    const McpToolDescriptor& tool = source.Tools()[index];
    const std::string& qualified = names[index];
    const ToolExposure exposure = ResolveMcpToolExposure(
        options.default_exposure, options.tool_exposure, tool.name);

    DynamicTool dynamic;
    dynamic.schema = pike::ai::ToolSchema{
        .name = qualified,
        .description = tool.description,
        .parameters_json = tool.input_schema_json,
    };
    dynamic.exposure = exposure;
    ToolNamespace ns_info{
        .name = ns,
        .description = options.server_description,
        .instructions = source.Instructions(),
    };
    if (server != ns) {
      ns_info.aliases.push_back(server);
    }
    dynamic.tool_namespace = std::move(ns_info);
    dynamic.output_schema_json = tool.output_schema_json;
    dynamic.start =
        [&source, tool_name = tool.name, server_name = server](
            const ToolCallRequest& request,
            DynamicTool::CompletionCallback on_complete) -> pike::AsyncOp {
      pike::AsyncOp op = source.StartCallTool(
          tool_name, request.arguments,
          [server_name, tool_name, cb = std::move(on_complete)](
              McpResult<McpCallResult> result) mutable {
            if (cb) {
              cb(TranslateMcpCallResult(server_name, tool_name,
                                        std::move(result)));
            }
          });
      return pike::AsyncOp{.op = op.op, .cancel = std::move(op.cancel)};
    };
    const Status registered = pipeline.RegisterTool(std::move(dynamic));
    if (!registered.has_value()) {
      for (std::size_t rollback = 0; rollback < index; ++rollback) {
        (void)pipeline.UnregisterTool(names[rollback]);
      }
      return registered;
    }
  }
  if (options.registered_names_out != nullptr) {
    for (const std::string& name : names) {
      options.registered_names_out->push_back(name);
    }
  }
  return Ok();
}

Result<std::vector<std::string>> RegisterMcpResourceTools(
    pike::EventLoop& loop, ToolPipeline& pipeline,
    std::vector<McpToolSource*> resource_sources, ToolExposure exposure) {
  if (resource_sources.empty() || exposure == ToolExposure::kHidden) {
    return std::vector<std::string>{};
  }

  auto shared_sources = std::make_shared<std::vector<McpToolSource*>>(
      std::move(resource_sources));
  std::vector<std::string> registered;
  auto rollback = [&]() {
    for (const std::string& name : registered) {
      (void)pipeline.UnregisterTool(name);
    }
  };

  DynamicTool list_res;
  list_res.schema = pike::ai::ToolSchema{
      .name = "list_mcp_resources",
      .description =
          "List available MCP resources from connected MCP servers. "
          "Optionally filter by server name and paginate with cursor.",
      .parameters_json =
          R"json({"type":"object","properties":{"server":{"type":"string","description":"Optional MCP server name"},"cursor":{"type":"string","description":"Pagination cursor (requires server)"}},"additionalProperties":false})json",
  };
  list_res.exposure = exposure;
  list_res.start = [&loop, shared_sources](const ToolCallRequest& req,
                                           DynamicTool::CompletionCallback cb) {
    return StartListResourcesTool(loop, *shared_sources, req, std::move(cb));
  };
  PIKE_TRY(pipeline.RegisterTool(std::move(list_res)));
  registered.push_back("list_mcp_resources");

  DynamicTool list_tpl;
  list_tpl.schema = pike::ai::ToolSchema{
      .name = "list_mcp_resource_templates",
      .description =
          "List available MCP resource URI templates from connected MCP "
          "servers.",
      .parameters_json =
          R"json({"type":"object","properties":{"server":{"type":"string","description":"Optional MCP server name"},"cursor":{"type":"string","description":"Pagination cursor (requires server)"}},"additionalProperties":false})json",
  };
  list_tpl.exposure = exposure;
  list_tpl.start = [&loop, shared_sources](const ToolCallRequest& req,
                                           DynamicTool::CompletionCallback cb) {
    return StartListResourceTemplatesTool(loop, *shared_sources, req,
                                          std::move(cb));
  };
  if (const Status st = pipeline.RegisterTool(std::move(list_tpl));
      !st.has_value()) {
    rollback();
    return std::unexpected(st.error());
  }
  registered.push_back("list_mcp_resource_templates");

  DynamicTool read_res;
  read_res.schema = pike::ai::ToolSchema{
      .name = "read_mcp_resource",
      .description =
          "Read a specific MCP resource by server name and resource URI.",
      .parameters_json =
          R"({"type":"object","properties":{"server":{"type":"string","description":"MCP server name"},"uri":{"type":"string","description":"Resource URI to read"}},"required":["server","uri"],"additionalProperties":false})",
  };
  read_res.exposure = exposure;
  read_res.start = [shared_sources](const ToolCallRequest& req,
                                    DynamicTool::CompletionCallback cb) {
    return StartReadResourceTool(*shared_sources, req, std::move(cb));
  };
  if (const Status st = pipeline.RegisterTool(std::move(read_res));
      !st.has_value()) {
    rollback();
    return std::unexpected(st.error());
  }
  registered.push_back("read_mcp_resource");

  return registered;
}

bool McpPeerClientBase::Running() const noexcept { return Peer().Running(); }

const std::string& McpPeerClientBase::ServerName() const noexcept {
  return Peer().ServerName();
}

const McpServerInfo& McpPeerClientBase::Info() const noexcept {
  return Peer().Info();
}

bool McpPeerClientBase::HasResources() const noexcept {
  return Peer().HasResources();
}

const std::string& McpPeerClientBase::Instructions() const noexcept {
  return Peer().Instructions();
}

const std::vector<McpToolDescriptor>& McpPeerClientBase::Tools()
    const noexcept {
  return Peer().Tools();
}

namespace {

template <typename ResultT, typename StartFn>
pike::AsyncOp WrapPeerOp(pike::EventLoop& loop,
                         std::move_only_function<void(ResultT)> on_complete,
                         StartFn&& start_fn) {
  const pike::OpId op = loop.CreateOp();
  pike::AsyncOp inner = std::forward<StartFn>(start_fn)(
      [&loop, op, cb = std::move(on_complete)](ResultT result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return pike::AsyncOp{.op = op, .cancel = std::move(inner.cancel)};
}

}  // namespace

pike::AsyncOp McpPeerClientBase::StartCallTool(
    std::string_view tool_name, std::string_view arguments_json,
    CallToolCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpCallResult>>(
      PeerLoop(), std::move(on_complete), [&](CallToolCallback cb) {
        return Peer().StartCallTool(tool_name, arguments_json,
                                    timeout.value_or(DefaultRequestTimeout()),
                                    MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartListResources(
    std::string_view cursor, ListResourcesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpResourcesPage>>(
      PeerLoop(), std::move(on_complete), [&](ListResourcesCallback cb) {
        return Peer().StartListResources(
            cursor, timeout.value_or(DefaultRequestTimeout()),
            MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartListResourceTemplates(
    std::string_view cursor, ListResourceTemplatesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpResourceTemplatesPage>>(
      PeerLoop(), std::move(on_complete),
      [&](ListResourceTemplatesCallback cb) {
        return Peer().StartListResourceTemplates(
            cursor, timeout.value_or(DefaultRequestTimeout()),
            MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartReadResource(
    std::string_view uri, ReadResourceCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpReadResourceResult>>(
      PeerLoop(), std::move(on_complete), [&](ReadResourceCallback cb) {
        return Peer().StartReadResource(
            uri, timeout.value_or(DefaultRequestTimeout()), MakePeerExchange(),
            std::move(cb));
      });
}

}  // namespace pike::tools
