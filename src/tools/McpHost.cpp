#include "pike/tools/McpHost.hpp"

#include "McpInternal.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::json::BuildJsonSchema;
using pike::json::DecodePolicy;
using pike::json::Field;
using pike::json::InvalidFieldPolicy;
using pike::json::UnknownKeyPolicy;

constexpr std::size_t kMaxMcpToolNameLength = 64;
constexpr std::size_t kMaxMcpOutputBytes = std::size_t{20} * 1024U;
constexpr std::chrono::milliseconds kToolsRefreshDebounceDelay{25};

std::string FormatByteSize(std::size_t bytes) {
  if (bytes < 1024U) return std::to_string(bytes) + "B";
  std::array<char, 32> buf{};
  constexpr std::size_t kOneMib = std::size_t{1024} * std::size_t{1024};
  if (bytes < kOneMib) {
    (void)std::snprintf(buf.data(), buf.size(), "%.1fKB",
                        static_cast<double>(bytes) / 1024.0);
    return buf.data();
  }
  (void)std::snprintf(buf.data(), buf.size(), "%.1fMB",
                      static_cast<double>(bytes) / (1024.0 * 1024.0));
  return buf.data();
}

bool IsTextMimeType(std::string_view mime_type) {
  if (mime_type.empty()) return false;
  const std::size_t semi = mime_type.find(';');
  const std::string lower = pike::ToLowerAscii(pike::TrimAscii(
      semi == std::string_view::npos ? mime_type : mime_type.substr(0, semi)));
  return lower.starts_with("text/") || lower == "application/json" ||
         lower.ends_with("+json") || lower.ends_with("+xml");
}

std::string ExtensionOfUri(std::string_view uri) {
  std::string_view path = uri;
  if (const std::size_t sep = path.find_first_of("?#");
      sep != std::string_view::npos) {
    path = path.substr(0, sep);
  }
  if (const std::size_t scheme = path.find("://");
      scheme != std::string_view::npos) {
    const std::size_t slash = path.find('/', scheme + 3U);
    path = slash == std::string_view::npos ? std::string_view{}
                                           : path.substr(slash);
  }
  if (const std::size_t slash = path.rfind('/');
      slash != std::string_view::npos) {
    path = path.substr(slash + 1U);
  }
  const std::size_t dot = path.rfind('.');
  if (dot == std::string_view::npos) return ".bin";
  const std::string_view ext = path.substr(dot);
  if (ext.size() < 2U || ext.size() > 9U) return ".bin";
  for (std::size_t i = 1U; i < ext.size(); ++i) {
    const char c = ext[i];
    const bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       (c >= '0' && c <= '9');
    if (!alnum) return ".bin";
  }
  return std::string{ext};
}

std::string ResolveMcpArtifactsDir(std::string_view configured_dir) {
  if (!configured_dir.empty()) return std::string{configured_dir};
  if (auto state_dir = pike::config::ResolveStateDir();
      state_dir.has_value() && !state_dir->empty()) {
    return pike::config::ArtifactsDir(*state_dir) + "/mcp";
  }
  std::error_code ec;
  const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec);
  if (!ec && !tmp.empty()) {
    return (tmp / "pike-mcp-artifacts").string();
  }
  return "/tmp/pike-mcp-artifacts";
}

Result<std::string> SaveMcpArtifact(std::string_view configured_dir,
                                    std::string_view bytes,
                                    std::string_view extension) {
  static std::atomic<std::uint64_t> seq{0};
  const std::uint64_t id = seq.fetch_add(1U, std::memory_order_relaxed) + 1U;
  const std::string dir = ResolveMcpArtifactsDir(configured_dir);
  const std::string path = dir + "/mcp-" +
                           std::to_string(static_cast<long>(::getpid())) + "-" +
                           std::to_string(id) + std::string{extension};
  PIKE_TRY(pike::WriteFileAtomically(path, bytes,
                                     {.mode = 0600,
                                      .create_parent_dirs = true,
                                      .fsync = false,
                                      .label = "MCP artifact"}));
  return path;
}

std::string LimitMcpTextOutput(
    std::string text, std::string_view artifacts_dir,
    std::vector<pike::ai::ContentBlock>* blocks = nullptr) {
  if (text.size() <= kMaxMcpOutputBytes) return text;
  auto is_boundary = [&text](std::size_t idx) noexcept {
    return idx >= text.size() ||
           (static_cast<unsigned char>(text[idx]) & 0xC0U) != 0x80U;
  };
  const std::size_t half = kMaxMcpOutputBytes / 2U;
  std::size_t head_end = half;
  while (head_end > 0U && !is_boundary(head_end)) --head_end;
  std::size_t tail_start = text.size() - (kMaxMcpOutputBytes - half);
  while (tail_start < text.size() && !is_boundary(tail_start)) ++tail_start;

  std::size_t removed_chars = 0U;
  for (std::size_t i = head_end; i < tail_start; ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
      ++removed_chars;
    }
  }
  std::size_t total_lines = 1U;
  for (const char c : text) {
    if (c == '\n') ++total_lines;
  }
  if (!text.empty() && text.back() == '\n' && total_lines > 0U) {
    --total_lines;
  }
  const std::size_t tokens = (text.size() + 3U) / 4U;

  std::string where;
  if (auto saved = SaveMcpArtifact(artifacts_dir, text, ".txt");
      saved.has_value()) {
    where = "\n\n[Full output: " + *saved + " (read it with offset/limit)]";
  } else {
    where =
        "\n\n[Could not save the full output: " + saved.error().message + "]";
  }

  std::string limited =
      "Warning: truncated output (original token count: " +
      std::to_string(tokens) +
      ")\nTotal output lines: " + std::to_string(total_lines) + "\n\n" +
      text.substr(0, head_end) + "\xE2\x80\xA6" +
      std::to_string(removed_chars) + " chars truncated\xE2\x80\xA6" +
      text.substr(tail_start) + where;

  if (blocks != nullptr && !blocks->empty()) {
    std::vector<pike::ai::ContentBlock> rebuilt;
    rebuilt.reserve(1U + blocks->size());
    rebuilt.push_back(pike::ai::TextBlock{.text = limited});
    for (pike::ai::ContentBlock& blk : *blocks) {
      if (std::holds_alternative<pike::ai::ImageBlock>(blk)) {
        rebuilt.push_back(std::move(blk));
      }
    }
    *blocks = std::move(rebuilt);
  }
  return limited;
}

struct BlobOutcome {
  bool is_text{false};
  std::string model_text{};
  std::string saved_path{};
  std::size_t decoded_size{0};
  std::string error{};
};

BlobOutcome MaterializeBinaryBlob(const McpResourceContent& item,
                                  std::string_view artifacts_dir) {
  BlobOutcome out{};
  const std::string_view mime_label = item.mime_type.empty()
                                          ? std::string_view{"unknown type"}
                                          : std::string_view{item.mime_type};
  auto decoded = pike::Base64Decode(item.blob);
  if (!decoded.has_value()) {
    out.error = decoded.error().message;
    out.model_text = "[Binary resource " + item.uri + " (" +
                     std::string{mime_label} +
                     ", 0B) could not be saved: " + out.error + "]";
    return out;
  }
  out.decoded_size = decoded->size();
  if (IsTextMimeType(item.mime_type)) {
    out.is_text = true;
    out.model_text = std::move(*decoded);
    return out;
  }
  const std::string kind =
      std::string{mime_label} + ", " + FormatByteSize(out.decoded_size);
  auto saved =
      SaveMcpArtifact(artifacts_dir, *decoded, ExtensionOfUri(item.uri));
  if (!saved.has_value()) {
    out.error = saved.error().message;
    out.model_text = "[Binary resource " + item.uri + " (" + kind +
                     ") could not be saved: " + out.error + "]";
    return out;
  }
  out.saved_path = std::move(*saved);
  out.model_text = "[Binary resource " + item.uri + " (" + kind +
                   ") saved to " + out.saved_path + "]";
  return out;
}

struct ListResourcesArgsWire {
  std::optional<std::string> server{};
  std::optional<std::string> cursor{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("server", &ListResourcesArgsWire::server,
              {.description =
                   "MCP server name. Omit to list every connected server with "
                   "resources."}),
        Field("cursor", &ListResourcesArgsWire::cursor,
              {.description =
                   "Opaque cursor from a previous call with the same server; "
                   "omit for the first page."}),
    };
  }
};

struct ReadResourceArgsWire {
  std::string server{};
  std::string uri{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("server", &ReadResourceArgsWire::server,
              {.description =
                   "MCP server name exactly as configured. Must match the "
                   "'server' field returned by list_mcp_resources.",
               .required = true}),
        Field("uri", &ReadResourceArgsWire::uri,
              {.description =
                   "Resource URI to read. Must be one of the URIs returned by "
                   "list_mcp_resources.",
               .required = true}),
    };
  }
};

std::string SanitizeIdentifierChars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  return out;
}

template <typename WireT>
Result<WireT> DecodeToolArgs(std::string_view arguments_json) {
  auto doc = pike::json::ParseDoc(
      arguments_json.empty() ? std::string_view{"{}"} : arguments_json);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid arguments JSON: " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return Fail(ErrorCode::kInvalidArgument, "arguments must be a JSON object");
  }
  WireT out{};
  PIKE_TRY(pike::json::FromJson(
      doc->Root(), out,
      DecodePolicy{.unknown_keys = UnknownKeyPolicy::kIgnore,
                   .invalid_fields = InvalidFieldPolicy::kWarnAndKeepDefault}));
  return out;
}

McpToolSource* FindResourceSource(const std::vector<McpToolSource*>& sources,
                                  std::string_view server_name) {
  for (McpToolSource* s : sources) {
    if (s != nullptr && s->Running() && s->ServerName() == server_name) {
      return s;
    }
  }
  return nullptr;
}

// The servers a resource tool asks: `server_name`, or all if it is empty.
std::vector<McpToolSource*> ResourceTargets(
    const std::vector<McpToolSource*>& sources, std::string_view server_name) {
  std::vector<McpToolSource*> out;
  if (!server_name.empty()) {
    if (auto* src = FindResourceSource(sources, server_name)) {
      out.push_back(src);
    }
    return out;
  }
  std::ranges::copy_if(sources, std::back_inserter(out), [](const auto* src) {
    return src != nullptr && src->Running() && src->HasResources();
  });
  return out;
}

Result<DynamicToolResult> TranslateMcpCallResult(
    const std::string& server_name, const std::string& tool_name,
    std::string_view artifacts_dir, McpResult<McpCallResult> result) {
  if (!result.has_value()) return std::unexpected(result.error().ToError());
  DynamicToolResult out{.content_blocks = std::move(result->content_blocks)};
  for (const McpResourceContent& blob_item : result->embedded_blobs) {
    BlobOutcome mat = MaterializeBinaryBlob(blob_item, artifacts_dir);
    if (!result->content_text.empty()) result->content_text.push_back('\n');
    result->content_text += mat.model_text;
    out.content_blocks.push_back(
        pike::ai::TextBlock{.text = std::move(mat.model_text)});
  }
  if (!result->structured_json.empty()) {
    out.structured_json = result->structured_json;
  } else if (!result->is_error && !result->result_without_meta_json.empty()) {
    out.structured_json = std::move(result->result_without_meta_json);
  }
  if (result->is_error) {
    out.content = LimitMcpTextOutput(
        "MCP tool '" + server_name + "__" + tool_name + "' reported an error" +
            (result->content_text.empty() ? "" : (": " + result->content_text)),
        artifacts_dir, &out.content_blocks);
    out.is_error = true;
    return out;
  }
  std::string raw_text = !result->content_text.empty()
                             ? std::move(result->content_text)
                             : std::move(result->structured_json);
  out.content = LimitMcpTextOutput(std::move(raw_text), artifacts_dir,
                                   &out.content_blocks);
  return out;
}

void AppendCommonItemFields(std::string_view srv, std::string_view key_name,
                            std::string_view key_val, std::string_view name,
                            std::string_view title, std::string_view desc,
                            std::string_view mime,
                            std::optional<std::int64_t> size, bool show_mime,
                            pike::json::Writer& w, std::string& text) {
  w.BeginObject();
  w.Field("server", srv);
  w.Field(key_name, key_val);
  if (!name.empty()) w.Field("name", name);
  if (!title.empty()) w.Field("title", title);
  if (!desc.empty()) w.Field("description", desc);
  if (!mime.empty()) w.Field("mimeType", mime);
  w.OptField("size", size);
  w.EndObject();
  text += std::string{srv} + ": " + std::string{key_val};
  if (!name.empty()) text += " (" + std::string{name} + ")";
  if (show_mime && !mime.empty()) text += " [" + std::string{mime} + "]";
  if (!desc.empty()) text += " — " + std::string{desc};
}

template <typename ItemT, typename PageT, typename StartFn, typename ExtractFn,
          typename FormatItemFn>
pike::AsyncOp StartListFanOutTool(
    pike::EventLoop& loop, const std::vector<McpToolSource*>& sources,
    std::string artifacts_dir, const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete,
    std::string_view json_array_key, std::string_view empty_text,
    StartFn start_fn, ExtractFn extract_fn, FormatItemFn format_item) {
  auto args = DecodeToolArgs<ListResourcesArgsWire>(request.arguments);
  if (!args.has_value()) {
    on_complete(std::unexpected(std::move(args.error())));
    return {};
  }
  const std::string server = args->server.value_or("");
  std::vector<McpToolSource*> targets = ResourceTargets(sources, server);
  if (targets.empty() && !server.empty()) {
    on_complete(Fail(ErrorCode::kNotFound,
                     "MCP server '" + server +
                         "' is not connected or does not expose resources"));
    return {};
  }
  if (targets.empty()) {
    on_complete(DynamicToolResult{
        .content = std::string{empty_text},
        .structured_json = R"({")" + std::string{json_array_key} + R"(":[]})",
    });
    return {};
  }

  auto run = [](std::vector<McpToolSource*> target_list, std::string cursor,
                std::string array_key, std::string empty_msg,
                std::string art_dir, StartFn start, ExtractFn extract,
                FormatItemFn fmt) -> pike::Task<Result<DynamicToolResult>> {
    const bool single = target_list.size() == 1;
    std::vector<pike::Task<std::pair<std::string, McpResult<PageT>>>> tasks;
    tasks.reserve(target_list.size());
    for (McpToolSource* src : target_list) {
      auto fetch = [](McpToolSource* s, std::string cur, StartFn st)
          -> pike::Task<std::pair<std::string, McpResult<PageT>>> {
        std::string srv = s->ServerName();
        auto page = co_await pike::AwaitAsyncOp<McpResult<PageT>>(
            [s, &cur, &st](auto cb) { return st(s, cur, std::move(cb)); });
        co_return std::pair{std::move(srv), std::move(page)};
      };
      tasks.push_back(fetch(src, single ? cursor : std::string{}, start));
    }
    auto results = co_await pike::WhenAll(std::move(tasks));
    std::vector<std::pair<std::string, ItemT>> items;
    std::string next_cursor;
    std::vector<std::string> errors;
    for (auto& [srv, page] : results) {
      if (!page.has_value()) {
        errors.push_back(page.error().ToError().message);
      } else {
        extract(srv, std::move(*page), items, next_cursor, single);
      }
    }
    pike::json::Writer w;
    w.BeginObject();
    w.BeginArray(array_key);
    std::string text;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0) text.push_back('\n');
      fmt(items[i].first, items[i].second, w, text);
    }
    w.EndArray();
    if (!next_cursor.empty()) w.Field("nextCursor", next_cursor);
    w.EndObject();
    if (text.empty())
      text = empty_msg;
    else if (!next_cursor.empty())
      text += "\n\nNext cursor: " + next_cursor;
    for (const std::string& e : errors) text += "\n[error] " + e;
    co_return DynamicToolResult{
        .content = LimitMcpTextOutput(std::move(text), art_dir),
        .structured_json = w.Finish()};
  };

  return detail::LaunchCancelableTask<Result<DynamicToolResult>>(
      loop,
      run(std::move(targets), std::move(args->cursor).value_or(""),
          std::string{json_array_key}, std::string{empty_text},
          std::move(artifacts_dir), std::move(start_fn), std::move(extract_fn),
          std::move(format_item)),
      std::move(on_complete), []() -> Result<DynamicToolResult> {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

pike::AsyncOp StartReadResourceTool(
    const std::vector<McpToolSource*>& sources, std::string artifacts_dir,
    const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto args = DecodeToolArgs<ReadResourceArgsWire>(request.arguments);
  if (!args.has_value()) {
    on_complete(std::unexpected(std::move(args.error())));
    return {};
  }
  if (args->server.empty() || args->uri.empty()) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "read_mcp_resource requires both 'server' and 'uri'"));
    return {};
  }
  if (IsMcpUiResource(args->uri)) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "UI resources (ui://) are not readable by tools"));
    return {};
  }
  McpToolSource* src = FindResourceSource(sources, args->server);
  if (src == nullptr) {
    on_complete(Fail(ErrorCode::kNotFound,
                     "MCP server '" + args->server +
                         "' is not connected or does not expose resources"));
    return {};
  }
  return src->StartReadResource(
      args->uri,
      [artifacts_dir = std::move(artifacts_dir), cb = std::move(on_complete)](
          McpResult<McpReadResourceResult> res) mutable {
        if (!cb) return;
        if (!res.has_value()) {
          cb(std::unexpected(res.error().ToError()));
          return;
        }
        DynamicToolResult out;
        pike::json::Writer w;
        w.BeginObject();
        w.BeginArray("contents");
        for (const McpResourceContent& item : res->contents) {
          if (IsMcpUiResource(item.uri, item.mime_type)) continue;
          w.BeginObject();
          w.Field("uri", item.uri);
          if (!item.mime_type.empty()) w.Field("mimeType", item.mime_type);
          if (item.is_blob) {
            if (item.mime_type.starts_with("image/")) {
              w.Field("blob", item.blob);
              out.content_blocks.push_back(pike::ai::ImageBlock{
                  .data = item.blob, .mime_type = item.mime_type});
            } else {
              BlobOutcome mat = MaterializeBinaryBlob(item, artifacts_dir);
              if (mat.is_text) {
                w.Field("text", mat.model_text);
              } else if (!mat.saved_path.empty()) {
                w.Field("path", mat.saved_path);
                w.Field("size", static_cast<std::uint64_t>(mat.decoded_size));
              } else {
                w.Field("error", mat.error);
              }
              if (!out.content.empty()) out.content.push_back('\n');
              out.content += mat.model_text;
              out.content_blocks.push_back(
                  pike::ai::TextBlock{.text = std::move(mat.model_text)});
            }
          } else {
            w.Field("text", item.text);
            if (!out.content.empty()) out.content.push_back('\n');
            out.content += item.text;
            out.content_blocks.push_back(
                pike::ai::TextBlock{.text = item.text});
          }
          w.EndObject();
        }
        w.EndArray();
        w.EndObject();
        out.structured_json = w.Finish();
        out.content = LimitMcpTextOutput(std::move(out.content), artifacts_dir,
                                         &out.content_blocks);
        cb(std::move(out));
      });
}

}  // namespace

ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name) {
  for (const auto& [pat, exp] : tool_exposure) {
    if (pat.find('*') == std::string::npos && pat == raw_tool_name) return exp;
  }
  for (const auto& [pat, exp] : tool_exposure) {
    if (pat.find('*') != std::string::npos &&
        detail::MatchesToolPattern(pat, raw_tool_name)) {
      return exp;
    }
  }
  return server_exposure;
}

std::string McpQualifiedToolName(std::string_view server, std::string_view tool,
                                 const std::unordered_set<std::string>& taken) {
  const std::string sanitized = SanitizeIdentifierChars(
      "mcp__" + std::string{server} + "__" + std::string{tool});
  if (sanitized.size() <= kMaxMcpToolNameLength && !taken.contains(sanitized)) {
    return sanitized;
  }
  std::string key;
  key.reserve(server.size() + 1 + tool.size());
  key.append(server).push_back('\0');
  key.append(tool);
  const std::string hash = pike::Sha256Hex(key).substr(0U, 8U);
  const std::size_t prefix =
      std::min(sanitized.size(), kMaxMcpToolNameLength - hash.size() - 1);
  return sanitized.substr(0, prefix) + "_" + hash;
}

namespace {

Status RegisterServerTools(
    ToolPipeline& pipeline, McpToolSource& source,
    const McpServerDefinition& def, const std::string& artifacts_dir,
    std::vector<std::string>& registered_out,
    std::function<void(const McpResult<McpCallResult>&)> on_call_result = {}) {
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
    std::string qualified =
        McpQualifiedToolName(server, tool.name, batch_names);
    if (pipeline.HasTool(qualified)) {
      return Fail(
          ErrorCode::kAlreadyExists,
          "MCP tool '" + qualified + "' conflicts with an existing tool");
    }
    batch_names.insert(qualified);
    names.push_back(std::move(qualified));
  }
  for (std::size_t i = 0; i < source.Tools().size(); ++i) {
    const McpToolDescriptor& tool = source.Tools()[i];
    ToolNamespace ns_info{.name = ns,
                          .description = def.description,
                          .instructions = source.Instructions()};
    if (server != ns) ns_info.aliases.push_back(server);
    DynamicTool dynamic{
        .schema = {.name = names[i],
                   .description = tool.description,
                   .parameters_json = tool.input_schema_json},
        .exposure =
            ResolveMcpToolExposure(def.exposure, def.tool_exposure, tool.name),
        .tool_namespace = std::move(ns_info),
        .mcp_server = server,
        .mcp_tool_name = tool.name,
        .read_only = tool.read_only,
        .output_schema_json =
            tool.output_schema_json.empty()
                ? std::nullopt
                : std::optional<std::string>{tool.output_schema_json},
        .start =
            [&source, tool_name = tool.name, server_name = server,
             artifacts_dir,
             on_call_result](const ToolCallRequest& req,
                             DynamicTool::CompletionCallback on_complete) {
              return source.StartCallTool(
                  tool_name, req.arguments,
                  [server_name, tool_name, artifacts_dir, on_call_result,
                   cb = std::move(on_complete)](
                      McpResult<McpCallResult> res) mutable {
                    if (auto notify = on_call_result) {
                      notify(res);
                    }
                    if (cb) {
                      cb(TranslateMcpCallResult(server_name, tool_name,
                                                artifacts_dir, std::move(res)));
                    }
                  },
                  req.id);
            },
        .watch_operator_wait =
            [&source](const ToolCallRequest&,
                      std::function<void(bool)> observer) {
              return source.WatchOperatorWait(std::move(observer));
            },
    };
    if (const Status reg = pipeline.RegisterTool(std::move(dynamic));
        !reg.has_value()) {
      for (std::size_t r = 0; r < i; ++r)
        (void)pipeline.UnregisterTool(names[r]);
      return reg;
    }
  }
  registered_out.insert(registered_out.end(), names.begin(), names.end());
  return Ok();
}

template <typename ItemT, typename PageT, typename GetItemsFn,
          typename GetUriFn>
void ExtractFilteredPage(const std::string& srv, PageT page,
                         std::vector<std::pair<std::string, ItemT>>& out,
                         std::string& next, bool single, GetItemsFn get_items,
                         GetUriFn get_uri) {
  for (auto& item : get_items(page)) {
    if (!IsMcpUiResource(get_uri(item), item.mime_type)) {
      out.emplace_back(srv, std::move(item));
    }
  }
  if (single && !page.next_cursor.empty()) next = std::move(page.next_cursor);
}

Result<std::vector<std::string>> RegisterMcpResourceTools(
    pike::EventLoop& loop, ToolPipeline& pipeline,
    std::vector<McpToolSource*> resource_sources, ToolExposure exposure,
    std::string artifacts_dir) {
  if (resource_sources.empty() || exposure == ToolExposure::kHidden) {
    return std::vector<std::string>{};
  }
  auto shared = std::make_shared<std::vector<McpToolSource*>>(
      std::move(resource_sources));
  const std::string list_schema = BuildJsonSchema<ListResourcesArgsWire>();
  const std::string read_schema = BuildJsonSchema<ReadResourceArgsWire>();
  std::vector<std::string> registered;
  auto reg_one = [&](DynamicTool tool) -> Status {
    std::string name = tool.schema.name;
    tool.watch_operator_wait = [shared](const ToolCallRequest& req,
                                        const auto& observer) {
      const auto args = pike::json::ParseDoc(req.arguments);
      const auto server =
          args.has_value() ? args->Root().GetString("server") : std::nullopt;
      auto handles = std::make_shared<std::vector<std::shared_ptr<void>>>();
      for (auto* src : ResourceTargets(*shared, server.value_or(""))) {
        handles->push_back(src->WatchOperatorWait(observer));
      }
      return handles;
    };
    if (const Status st = pipeline.RegisterTool(std::move(tool));
        !st.has_value()) {
      for (const std::string& n : registered) (void)pipeline.UnregisterTool(n);
      return st;
    }
    registered.push_back(std::move(name));
    return Ok();
  };

  static constexpr std::string_view kListResourcesOutputSchema =
      R"JSON({"type":"object","properties":{"resources":{"type":"array","items":{"type":"object","properties":{"server":{"type":"string"},"uri":{"type":"string"},"name":{"type":"string"},"title":{"type":"string"},"description":{"type":"string"},"mimeType":{"type":"string"},"size":{"type":"integer"}},"required":["server","uri","name"]}},"nextCursor":{"type":"string"}},"required":["resources"]})JSON";
  static constexpr std::string_view kListTemplatesOutputSchema =
      R"JSON({"type":"object","properties":{"resourceTemplates":{"type":"array","items":{"type":"object","properties":{"server":{"type":"string"},"uriTemplate":{"type":"string"},"name":{"type":"string"},"title":{"type":"string"},"description":{"type":"string"},"mimeType":{"type":"string"}},"required":["server","uriTemplate","name"]}},"nextCursor":{"type":"string"}},"required":["resourceTemplates"]})JSON";
  static constexpr std::string_view kReadResourceOutputSchema =
      R"JSON({"type":"object","properties":{"contents":{"type":"array","items":{"type":"object","properties":{"uri":{"type":"string"},"mimeType":{"type":"string"},"text":{"type":"string"},"blob":{"type":"string"},"path":{"type":"string"},"size":{"type":"integer"},"error":{"type":"string"}},"required":["uri"]}}},"required":["contents"]})JSON";

  PIKE_TRY(reg_one(DynamicTool{
      .schema =
          {.name = "list_mcp_resources",
           .description =
               "Lists resources provided by connected MCP servers (files, "
               "schemas, or application-specific context). Optionally filter "
               "by server name and paginate with cursor.",
           .parameters_json = list_schema},
      .exposure = exposure,
      .read_only = true,
      .output_schema_json = std::string{kListResourcesOutputSchema},
      .start =
          [&loop, shared, artifacts_dir](const ToolCallRequest& req,
                                         DynamicTool::CompletionCallback cb) {
            return StartListFanOutTool<McpResourceDescriptor, McpResourcesPage>(
                loop, *shared, artifacts_dir, req, std::move(cb), "resources",
                "No MCP resources found.",
                [](McpToolSource* s, std::string_view cur, auto done) {
                  return s->StartListResources(cur, std::move(done));
                },
                [](const std::string& srv, McpResourcesPage page, auto& items,
                   std::string& next, bool single) {
                  ExtractFilteredPage(
                      srv, std::move(page), items, next, single,
                      [](auto& p) -> auto& { return p.resources; },
                      [](const auto& r) -> std::string_view { return r.uri; });
                },
                [](const std::string& srv, const McpResourceDescriptor& r,
                   pike::json::Writer& w, std::string& text) {
                  AppendCommonItemFields(srv, "uri", r.uri, r.name, r.title,
                                         r.description, r.mime_type, r.size,
                                         true, w, text);
                });
          },
  }));
  PIKE_TRY(reg_one(DynamicTool{
      .schema = {.name = "list_mcp_resource_templates",
                 .description =
                     "Lists parameterized resource URI templates provided by "
                     "connected MCP servers. Optionally filter by server name "
                     "and paginate with cursor.",
                 .parameters_json = list_schema},
      .exposure = exposure,
      .read_only = true,
      .output_schema_json = std::string{kListTemplatesOutputSchema},
      .start =
          [&loop, shared, artifacts_dir](const ToolCallRequest& req,
                                         DynamicTool::CompletionCallback cb) {
            return StartListFanOutTool<McpResourceTemplateDescriptor,
                                       McpResourceTemplatesPage>(
                loop, *shared, artifacts_dir, req, std::move(cb),
                "resourceTemplates", "No MCP resource templates found.",
                [](McpToolSource* s, std::string_view cur, auto done) {
                  return s->StartListResourceTemplates(cur, std::move(done));
                },
                [](const std::string& srv, McpResourceTemplatesPage page,
                   auto& items, std::string& next, bool single) {
                  ExtractFilteredPage(
                      srv, std::move(page), items, next, single,
                      [](auto& p) -> auto& { return p.templates; },
                      [](const auto& t) -> std::string_view {
                        return t.uri_template;
                      });
                },
                [](const std::string& srv,
                   const McpResourceTemplateDescriptor& t,
                   pike::json::Writer& w, std::string& text) {
                  AppendCommonItemFields(
                      srv, "uriTemplate", t.uri_template, t.name, t.title,
                      t.description, t.mime_type, std::nullopt, false, w, text);
                });
          },
  }));
  PIKE_TRY(reg_one(DynamicTool{
      .schema =
          {.name = "read_mcp_resource",
           .description =
               "Read a specific resource from a connected MCP server given the "
               "server name and resource URI. Text outputs exceeding 20KB are "
               "truncated with the full output saved to a file; non-image "
               "binary blobs are saved to a file whose path is returned.",
           .parameters_json = read_schema},
      .exposure = exposure,
      .read_only = true,
      .output_schema_json = std::string{kReadResourceOutputSchema},
      .start =
          [shared, artifacts_dir = std::move(artifacts_dir)](
              const ToolCallRequest& req, DynamicTool::CompletionCallback cb) {
            return StartReadResourceTool(*shared, artifacts_dir, req,
                                         std::move(cb));
          },
  }));
  return registered;
}

int ExposureRank(ToolExposure exposure) noexcept {
  if (exposure == ToolExposure::kDirect) return 3;
  if (exposure == ToolExposure::kCodemode) return 2;
  if (exposure == ToolExposure::kDeferred) return 1;
  return 0;
}

McpServerSnapshot MakeBaseSnapshot(const McpServerDefinition& def) {
  return {
      .name = def.Name(),
      .scope = def.scope,
      .source_path = def.source_path,
      .override_path = def.override_path,
      .transport = def.transport,
      .enabled = def.enabled,
      .exposure = def.exposure,
      .state =
          def.enabled ? McpServerState::kConnecting : McpServerState::kDisabled,
      .summary = McpServerSummary(def.description, {}),
  };
}

bool OAuthConfigEqual(const std::optional<McpOAuthConfig>& a,
                      const std::optional<McpOAuthConfig>& b) noexcept {
  return a == b;
}

bool ServerTransportEqual(const McpServerDefinition& a,
                          const McpServerDefinition& b) noexcept {
  if (a.transport != b.transport || a.enabled != b.enabled) return false;
  if (a.transport == McpTransport::kStdio) {
    return a.stdio.name == b.stdio.name && a.stdio.argv == b.stdio.argv &&
           a.stdio.env == b.stdio.env && a.stdio.cwd == b.stdio.cwd &&
           a.stdio.initialize_timeout == b.stdio.initialize_timeout &&
           a.stdio.request_timeout == b.stdio.request_timeout &&
           a.stdio.max_frame_bytes == b.stdio.max_frame_bytes &&
           a.stdio.max_stderr_bytes == b.stdio.max_stderr_bytes;
  }
  return a.http.name == b.http.name && a.http.url == b.http.url &&
         a.http.headers == b.http.headers &&
         a.http.initialize_timeout == b.http.initialize_timeout &&
         a.http.request_timeout == b.http.request_timeout &&
         a.http.max_response_bytes == b.http.max_response_bytes &&
         OAuthConfigEqual(a.http.oauth, b.http.oauth) &&
         a.http.credential_store_path == b.http.credential_store_path;
}

bool ServerDefsEqual(const McpServerDefinition& a,
                     const McpServerDefinition& b) noexcept {
  return ServerTransportEqual(a, b) && a.exposure == b.exposure &&
         a.tool_exposure == b.tool_exposure && a.description == b.description;
}

struct TopologyToolSig {
  std::string qualified_name{};
  std::string raw_name{};
  std::string description{};
  std::string input_schema_json{};
  std::string output_schema_json{};
  ToolExposure exposure{ToolExposure::kCodemode};
  bool operator==(const TopologyToolSig&) const = default;
};

struct TopologyServerSig {
  std::string name{};
  std::string summary{};
  ToolExposure exposure{ToolExposure::kCodemode};
  bool has_resources{false};
  std::vector<TopologyToolSig> tools{};
  bool operator==(const TopologyServerSig&) const = default;
};

struct TopologySignature {
  std::string rendered_section{};
  std::vector<TopologyServerSig> servers{};
  bool operator==(const TopologySignature&) const = default;
};

}  // namespace

std::string McpNamespace(std::string_view server) {
  return "mcp__" + SanitizeIdentifierChars(server);
}

std::string McpServerSummary(std::string_view description,
                             std::string_view instructions) {
  std::string_view text = pike::TrimAscii(description);
  if (text.empty()) text = pike::TrimAscii(instructions);
  if (text.empty()) return {};
  if (const std::size_t nl = text.find('\n'); nl != std::string_view::npos) {
    text = text.substr(0, nl);
  }
  return std::string{pike::TrimAscii(text)};
}

// ---- McpHost ---------------------------------------------------------------

struct McpHost::Impl {
  struct IndirectExposureFlags {
    bool has_codemode{false};
    bool has_deferred{false};
  };

  // What `RenderMcpServersSection` said of a connected server.
  struct ServerListing {
    IndirectExposureFlags exposures{};
    std::string summary{};
    bool resource_note{false};
  };

  struct ServerEntry {
    McpServerDefinition def{};
    std::unique_ptr<McpToolSource> client{};
    McpServerSnapshot snapshot{};
    std::vector<std::string> registered_tools{};
    std::vector<std::string> suspended_tools{};
    // While connecting: the listing of the working connection being replaced.
    std::optional<ServerListing> replaced_listing{};
    pike::ActiveTaskSlot connect_slot{};
    pike::ActiveTaskSlot refresh_slot{};
    pike::ScopedLoopTimer refresh_debounce_timer{};
    bool refresh_pending{false};
    bool refresh_in_flight{false};
  };

  std::unique_ptr<pike::HttpClient> owned_http{};
  pike::HttpClient* shared_http{nullptr};
  OAuthPromptCallback on_oauth{};
  McpAuthRefreshCallback on_auth_refresh{};
  std::function<void()> on_state_changed{};
  std::function<void(std::string)> on_diagnostic{};
  McpElicitationHandler on_elicitation{};
  std::optional<std::string> workspace_root{};
  std::string artifacts_dir{};
  bool fail_fast{true};
  bool auto_enable_codemode{true};
  bool warned_unreachable{false};
  std::vector<std::unique_ptr<ServerEntry>> entries{};
  ToolPipeline* pipeline{nullptr};
  pike::EventLoop* event_loop{nullptr};
  std::vector<std::string> resource_tools{};
  std::vector<std::string> suspended_resources{};
  struct NamespaceWaiter {
    std::uint64_t id{0};
    std::string ns{};
    std::move_only_function<void(bool ready)> on_done{};
  };

  std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>>
      active_ops{};
  std::vector<NamespaceWaiter> namespace_waiters{};
  std::uint64_t next_op_id{1};
  pike::LifetimeOwner<Impl> lifetime{this};

  Impl() = default;
  ~Impl() {
    Stop();
    owned_http.reset();
  }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[nodiscard]] bool ContainsEntry(const ServerEntry* ptr) const noexcept {
    return std::ranges::any_of(entries,
                               [ptr](const auto& e) { return e.get() == ptr; });
  }

  [[nodiscard]] ServerEntry* FindEntryByName(
      std::string_view name) const noexcept {
    for (const auto& e : entries) {
      if (e->def.Name() == name) return e.get();
    }
    return nullptr;
  }

  [[nodiscard]] bool CanReachResourceTools() const {
    return pipeline->CanReachTool("list_mcp_resources") &&
           pipeline->CanReachTool("list_mcp_resource_templates") &&
           pipeline->CanReachTool("read_mcp_resource");
  }

  // Must run before anything of the old connection is torn down.
  void MarkConnecting(ServerEntry& entry) {
    if (entry.snapshot.state == McpServerState::kConnected) {
      entry.replaced_listing =
          ServerListing{.exposures = InspectIndirectExposures(entry, true),
                        .summary = entry.snapshot.summary,
                        .resource_note = entry.snapshot.has_resources &&
                                         CanReachResourceTools()};
    } else if (entry.snapshot.state != McpServerState::kConnecting) {
      entry.replaced_listing.reset();
    }
    entry.snapshot.state = McpServerState::kConnecting;
  }

  // Null unless `e` is replacing a working connection.
  [[nodiscard]] static const ServerListing* ReplacedListing(
      const ServerEntry& e) noexcept {
    return e.snapshot.state == McpServerState::kConnecting &&
                   e.replaced_listing.has_value()
               ? &*e.replaced_listing
               : nullptr;
  }

  [[nodiscard]] static IndirectExposureFlags InspectIndirectExposures(
      const ServerEntry& e, bool connected) noexcept {
    IndirectExposureFlags flags{};
    if (connected && e.client != nullptr && !e.client->Tools().empty()) {
      for (const McpToolDescriptor& tool : e.client->Tools()) {
        const ToolExposure exp = ResolveMcpToolExposure(
            e.def.exposure, e.def.tool_exposure, tool.name);
        if (exp == ToolExposure::kCodemode) flags.has_codemode = true;
        if (exp == ToolExposure::kDeferred) flags.has_deferred = true;
      }
      return flags;
    }
    if (e.def.exposure == ToolExposure::kCodemode) flags.has_codemode = true;
    if (e.def.exposure == ToolExposure::kDeferred) flags.has_deferred = true;
    for (const auto& [_, exp] : e.def.tool_exposure) {
      if (exp == ToolExposure::kCodemode) flags.has_codemode = true;
      if (exp == ToolExposure::kDeferred) flags.has_deferred = true;
    }
    return flags;
  }

  [[nodiscard]] static std::string TruncateServerSummary(
      std::string_view text, std::size_t max_chars) {
    const std::string_view trimmed = pike::TrimAscii(text);
    if (trimmed.empty() || max_chars == 0U) return {};
    if (trimmed.size() <= max_chars) return std::string{trimmed};
    if (max_chars <= 3U) return {};
    const std::size_t cut = pike::utf8::SafeCutHead(trimmed, max_chars - 3U);
    std::string out{pike::TrimAscii(trimmed.substr(0U, cut))};
    if (!out.empty()) out += "...";
    return out;
  }

  [[nodiscard]] static std::string FormatOmittedServersLine(
      std::size_t omitted) {
    if (omitted == 0U) return {};
    return "\n- ... " + std::to_string(omitted) + " more server" +
           (omitted == 1U ? "" : "s") + ".";
  }

  [[nodiscard]] std::string RenderMcpServersSection() const {
    constexpr std::size_t kMaxServersSectionChars = 4096U;
    constexpr std::size_t kMaxServerDescriptionChars = 250U;

    struct ListedServer {
      const ServerEntry* entry{nullptr};
      std::string_view reach{};
      std::string_view summary{};
      bool connecting{false};
    };

    std::vector<ListedServer> listed;
    bool any_codemode = false;
    bool any_tool_search = false;
    bool any_resources = false;
    bool keeps_resource_note = false;
    if (!pipeline) return {};
    const auto active = pipeline->ActiveToolNames();
    const bool can_search =
        std::ranges::find(active, "tool_search") != active.end();
    const bool can_script =
        std::ranges::find(active, "codemode") != active.end();
    if (!can_search && !can_script) return {};

    for (const auto& ep : entries) {
      const auto& e = *ep;
      const bool connected = e.snapshot.state == McpServerState::kConnected;
      const bool connecting = e.snapshot.state == McpServerState::kConnecting;
      if ((!connected && !connecting) || !e.def.enabled) continue;

      // A reconnecting server is listed as before until it settles.
      const ServerListing* replaced = ReplacedListing(e);
      const IndirectExposureFlags flags =
          replaced ? replaced->exposures
                   : InspectIndirectExposures(e, connected);
      if (!flags.has_codemode && !flags.has_deferred) continue;

      const bool script = can_script && (pipeline->ScriptOnlyMode() ||
                                         flags.has_codemode || !can_search);
      const std::string_view reach = script ? "codemode" : "tool_search";
      any_codemode |= script;
      any_tool_search |= !script;
      any_resources |= (connected && e.snapshot.has_resources);
      keeps_resource_note |= replaced && replaced->resource_note;
      listed.push_back(
          {.entry = &e,
           .reach = reach,
           .summary = replaced ? replaced->summary : e.snapshot.summary,
           .connecting = connecting && !replaced});
    }

    if (listed.empty()) return {};

    std::sort(listed.begin(), listed.end(),
              [](const ListedServer& a, const ListedServer& b) {
                return a.entry->snapshot.name < b.entry->snapshot.name;
              });

    std::string intro = "MCP servers with tools available on demand.";
    if (any_codemode) {
      intro += " Call the tools of `codemode` servers from codemode scripts.";
    }
    if (any_tool_search) {
      intro +=
          " Discover tools of `tool_search` servers with `tool_search` and "
          "call matches directly on the next turn.";
    }

    std::vector<std::string> heads;
    heads.reserve(listed.size());
    for (const ListedServer& s : listed) {
      std::string head = "- " + McpNamespace(s.entry->snapshot.name) + " (" +
                         std::string{s.reach};
      if (s.connecting) head += ", connecting";
      head += ")";
      heads.push_back(std::move(head));
    }

    const std::string resource_note =
        keeps_resource_note || (any_resources && CanReachResourceTools())
            ? "\nUse `list_mcp_resources`, `list_mcp_resource_templates`, and "
              "`read_mcp_resource` to inspect server resources."
            : std::string{};

    auto base_size = [&](std::size_t kept) -> std::size_t {
      std::size_t total = intro.size() + resource_note.size();
      for (std::size_t i = 0; i < kept; ++i) total += 1U + heads[i].size();
      return total + FormatOmittedServersLine(listed.size() - kept).size();
    };

    std::size_t kept = listed.size();
    while (kept > 0U && base_size(kept) > kMaxServersSectionChars) --kept;

    const std::size_t base = base_size(kept);
    const std::size_t remaining =
        base < kMaxServersSectionChars ? (kMaxServersSectionChars - base) : 0U;
    const std::size_t slot = kept == 0U ? 0U : (remaining / kept);
    const std::size_t per_server = std::min<std::size_t>(
        kMaxServerDescriptionChars, slot > 2U ? (slot - 2U) : 0U);

    std::string section = std::move(intro);
    for (std::size_t i = 0; i < kept; ++i) {
      section.push_back('\n');
      section += heads[i];
      if (const std::string summary =
              TruncateServerSummary(listed[i].summary, per_server);
          !summary.empty()) {
        section += ": " + summary;
      }
    }
    section += FormatOmittedServersLine(listed.size() - kept);
    section += resource_note;
    return section;
  }

  [[nodiscard]] TopologySignature CaptureTopologySignature(
      const std::string& rendered_section) const {
    TopologySignature sig;
    sig.rendered_section = rendered_section;
    for (const auto& ep : entries) {
      const ServerEntry& e = *ep;
      if (e.snapshot.state != McpServerState::kConnected ||
          e.def.exposure == ToolExposure::kHidden || e.client == nullptr ||
          !e.client->Running()) {
        continue;
      }
      TopologyServerSig ss{
          .name = e.snapshot.name,
          .summary = e.snapshot.summary,
          .exposure = e.def.exposure,
          .has_resources = e.snapshot.has_resources,
      };
      const auto& raw_tools = e.client->Tools();
      for (std::size_t i = 0;
           i < e.registered_tools.size() && i < raw_tools.size(); ++i) {
        const ToolExposure exp = ResolveMcpToolExposure(
            e.def.exposure, e.def.tool_exposure, raw_tools[i].name);
        if (exp == ToolExposure::kHidden) continue;
        ss.tools.push_back({
            .qualified_name = e.registered_tools[i],
            .raw_name = raw_tools[i].name,
            .description = raw_tools[i].description,
            .input_schema_json = raw_tools[i].input_schema_json,
            .output_schema_json = raw_tools[i].output_schema_json,
            .exposure = exp,
        });
      }
      std::sort(ss.tools.begin(), ss.tools.end(),
                [](const TopologyToolSig& a, const TopologyToolSig& b) {
                  return a.qualified_name < b.qualified_name;
                });
      sig.servers.push_back(std::move(ss));
    }
    std::sort(sig.servers.begin(), sig.servers.end(),
              [](const TopologyServerSig& a, const TopologyServerSig& b) {
                return a.name < b.name;
              });
    return sig;
  }

  void ApplyPolicyOnlyUpdate(ServerEntry& e, const McpServerDefinition& def) {
    e.def.exposure = def.exposure;
    e.def.tool_exposure = def.tool_exposure;
    e.def.description = def.description;
    e.snapshot.exposure = def.exposure;
    e.snapshot.summary = McpServerSummary(
        def.description,
        e.client != nullptr ? e.client->Instructions() : std::string_view{});
    if (pipeline != nullptr && e.client != nullptr && e.client->Running()) {
      const auto& raw_tools = e.client->Tools();
      for (std::size_t i = 0;
           i < e.registered_tools.size() && i < raw_tools.size(); ++i) {
        (void)pipeline->UpdateToolExposure(
            e.registered_tools[i],
            ResolveMcpToolExposure(e.def.exposure, e.def.tool_exposure,
                                   raw_tools[i].name));
      }
    }
  }

  [[nodiscard]] std::vector<std::string> ListConnectingNamespaces() const {
    std::vector<std::string> out;
    for (const auto& ep : entries) {
      if (ep->snapshot.state != McpServerState::kConnecting) continue;
      if (ep->def.exposure == ToolExposure::kHidden &&
          std::ranges::none_of(ep->def.tool_exposure, [](const auto& rule) {
            return rule.second != ToolExposure::kHidden;
          }))
        continue;
      std::string ns = SanitizeIdentifierChars(ep->def.Name());
      if (!ns.empty() && !std::ranges::contains(out, ns))
        out.push_back(std::move(ns));
    }
    return out;
  }

  [[nodiscard]] std::optional<McpServerState> NamespaceState(
      std::string_view ns) const {
    for (const auto& ep : entries) {
      if (SanitizeIdentifierChars(ep->def.Name()) == ns) {
        return ep->snapshot.state;
      }
    }
    return std::nullopt;
  }

  void WakeSettledNamespaceWaiters() {
    std::vector<std::pair<std::move_only_function<void(bool)>, bool>> to_fire;
    std::vector<NamespaceWaiter> remaining;
    for (NamespaceWaiter& w : namespace_waiters) {
      const auto st = NamespaceState(w.ns);
      if (!st.has_value() || *st != McpServerState::kConnecting) {
        to_fire.emplace_back(std::move(w.on_done),
                             st == McpServerState::kConnected);
      } else {
        remaining.push_back(std::move(w));
      }
    }
    namespace_waiters = std::move(remaining);
    for (auto& [cb, ready] : to_fire) {
      if (cb) cb(ready);
    }
  }

  pike::AsyncOp WaitForNamespace(
      std::string_view ns, std::move_only_function<void(bool ready)> on_done) {
    const auto st = NamespaceState(ns);
    if (!st.has_value() || *st != McpServerState::kConnecting) {
      if (on_done) on_done(st == McpServerState::kConnected);
      return {};
    }
    const std::uint64_t wid = next_op_id++;
    namespace_waiters.push_back(NamespaceWaiter{
        .id = wid,
        .ns = std::string{ns},
        .on_done = std::move(on_done),
    });
    const auto weak = lifetime.Weak();
    return pike::AsyncOp{
        .cancel =
            [weak, wid]() {
              if (Impl* cur = weak.Get()) {
                std::erase_if(
                    cur->namespace_waiters,
                    [wid](const NamespaceWaiter& w) { return w.id == wid; });
              }
            },
    };
  }

  void NotifyStateChanged() {
    const auto weak = lifetime.Weak();
    WakeSettledNamespaceWaiters();
    if (!weak.Alive()) return;
    auto cb = on_state_changed;
    if (cb) cb();
  }

  void NotifyDiagnostic(std::string message) {
    auto cb = on_diagnostic;
    if (cb) cb(std::move(message));
  }

  static void CancelEntryRefresh(ServerEntry& entry) noexcept {
    entry.refresh_debounce_timer.Cancel();
    entry.refresh_slot.Cancel();
    entry.refresh_pending = false;
    entry.refresh_in_flight = false;
  }

  std::function<void(const McpResult<McpCallResult>&)> MakeCallResultObserver(
      ServerEntry* entry_ptr) {
    const auto weak = lifetime.Weak();
    return [weak, entry_ptr](const McpResult<McpCallResult>& res) {
      Impl* self = weak.Get();
      if (self == nullptr || !self->ContainsEntry(entry_ptr)) return;
      if (!res.has_value() && res.error().kind == McpErrorKind::kAuthRequired) {
        entry_ptr->snapshot.state = McpServerState::kNeedsAuth;
        entry_ptr->snapshot.error_message = res.error().ToError().message;
        if (!res.error().authorization_url.empty()) {
          entry_ptr->snapshot.authorization_url = res.error().authorization_url;
        }
        self->NotifyStateChanged();
      } else if (res.has_value() &&
                 entry_ptr->snapshot.state == McpServerState::kNeedsAuth) {
        entry_ptr->snapshot.state = McpServerState::kConnected;
        entry_ptr->snapshot.error_message.clear();
        entry_ptr->snapshot.authorization_url.clear();
        self->NotifyStateChanged();
      }
    };
  }

  void ApplyRefreshedServerTools(ServerEntry& entry) {
    if (pipeline == nullptr || entry.client == nullptr ||
        !entry.client->Running()) {
      return;
    }
    const std::unordered_set<std::string> old_set(
        entry.registered_tools.begin(), entry.registered_tools.end());
    std::unordered_set<std::string> candidate_names;
    for (const McpToolDescriptor& tool : entry.client->Tools()) {
      const std::string qualified = McpQualifiedToolName(
          entry.client->ServerName(), tool.name, candidate_names);
      if (pipeline->HasTool(qualified) && !old_set.contains(qualified)) {
        NotifyDiagnostic("MCP server '" + entry.def.Name() +
                         "' refreshed tool '" + qualified +
                         "' conflicts with an existing tool; keeping previous "
                         "registrations");
        return;
      }
      candidate_names.insert(qualified);
    }

    const TopologySignature before_sig =
        CaptureTopologySignature(RenderMcpServersSection());
    const std::vector<std::string> old_tools = entry.registered_tools;
    SuspendServerTools(entry);

    const Status reg = RegisterServerTools(
        *pipeline, *entry.client, entry.def, artifacts_dir,
        entry.registered_tools, MakeCallResultObserver(&entry));
    ForgetMissingTools(entry);
    if (!reg.has_value()) {
      entry.snapshot.state = McpServerState::kFailed;
      entry.snapshot.error_message = reg.error().message;
      entry.client.reset();
      if (RebuildResourceToolsAndAutoActivation()) NotifyStateChanged();
      return;
    }
    entry.snapshot.tool_names = entry.registered_tools;
    entry.snapshot.tool_count = entry.registered_tools.size();
    entry.snapshot.has_resources = entry.client->HasResources();
    entry.snapshot.summary =
        McpServerSummary(entry.def.description, entry.client->Instructions());
    if (!RebuildResourceToolsAndAutoActivation()) return;

    const TopologySignature after_sig =
        CaptureTopologySignature(RenderMcpServersSection());
    if (before_sig != after_sig || old_tools != entry.registered_tools) {
      NotifyStateChanged();
    }
  }

  void BeginToolsRefresh(ServerEntry* entry_ptr) {
    if (!ContainsEntry(entry_ptr) || !entry_ptr->refresh_pending ||
        entry_ptr->refresh_in_flight || entry_ptr->client == nullptr ||
        !entry_ptr->client->Running()) {
      if (ContainsEntry(entry_ptr) && !entry_ptr->refresh_in_flight) {
        entry_ptr->refresh_pending = false;
      }
      return;
    }
    entry_ptr->refresh_pending = false;
    entry_ptr->refresh_in_flight = true;
    const std::uint64_t gen = entry_ptr->refresh_slot.Begin();
    const auto weak = lifetime.Weak();
    pike::AsyncOp op = entry_ptr->client->StartRefreshTools(
        [weak, entry_ptr, gen](McpResult<void> res) mutable {
          Impl* self = weak.Get();
          if (self == nullptr || !self->ContainsEntry(entry_ptr) ||
              !entry_ptr->refresh_slot.IsCurrent(gen)) {
            return;
          }
          entry_ptr->refresh_slot.Clear(gen);
          entry_ptr->refresh_in_flight = false;
          if (!res.has_value()) {
            if (res.error().kind == McpErrorKind::kAuthRequired) {
              entry_ptr->snapshot.state = McpServerState::kNeedsAuth;
              entry_ptr->snapshot.error_message = res.error().ToError().message;
              if (!res.error().authorization_url.empty()) {
                entry_ptr->snapshot.authorization_url =
                    res.error().authorization_url;
              }
              self->NotifyStateChanged();
            } else if (res.error().kind != McpErrorKind::kCancelled) {
              self->NotifyDiagnostic("MCP server '" + entry_ptr->def.Name() +
                                     "' tools/list refresh failed: " +
                                     res.error().ToError().message);
            }
          } else {
            self->ApplyRefreshedServerTools(*entry_ptr);
          }
          self = weak.Get();
          if (self != nullptr && self->ContainsEntry(entry_ptr) &&
              entry_ptr->refresh_pending && entry_ptr->client != nullptr &&
              entry_ptr->client->Running()) {
            self->ScheduleToolsRefresh(entry_ptr);
          }
        });
    if (Impl* self = weak.Get(); self != nullptr &&
                                 self->ContainsEntry(entry_ptr) &&
                                 entry_ptr->refresh_slot.IsCurrent(gen)) {
      entry_ptr->refresh_slot.AttachOp(gen, std::move(op));
    } else {
      op.Cancel();
    }
  }

  void ScheduleToolsRefresh(ServerEntry* entry_ptr) {
    if (event_loop == nullptr || !ContainsEntry(entry_ptr) ||
        entry_ptr->snapshot.state != McpServerState::kConnected ||
        entry_ptr->client == nullptr || !entry_ptr->client->Running()) {
      return;
    }
    entry_ptr->refresh_pending = true;
    if (entry_ptr->refresh_in_flight) {
      return;
    }
    const auto weak = lifetime.Weak();
    entry_ptr->refresh_debounce_timer.ScheduleAfter(
        *event_loop, kToolsRefreshDebounceDelay, [weak, entry_ptr]() {
          if (Impl* self = weak.Get()) {
            self->BeginToolsRefresh(entry_ptr);
          }
        });
  }

  void HandleServerNotification(ServerEntry* entry_ptr,
                                const McpIncoming& frame) {
    if (!ContainsEntry(entry_ptr)) return;
    if (frame.method == "notifications/message") {
      if (std::string msg = FormatMcpLogNotification(entry_ptr->def.Name(),
                                                     frame.params_json);
          !msg.empty()) {
        NotifyDiagnostic(std::move(msg));
      }
      return;
    }
    if (frame.method == "notifications/tools/list_changed") {
      ScheduleToolsRefresh(entry_ptr);
    }
  }

  void TrackActiveOp(std::uint64_t id, std::move_only_function<void()> cancel) {
    active_ops.emplace_back(id, std::move(cancel));
  }

  void RemoveActiveOp(std::uint64_t id) noexcept {
    std::erase_if(active_ops,
                  [id](const auto& pair) { return pair.first == id; });
  }

  Result<pike::HttpClient*> EnsureHttpClient(pike::EventLoop& loop) {
    if (shared_http != nullptr) return shared_http;
    if (!owned_http) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created,
                            pike::HttpClient::Create(loop));
      owned_http = std::make_unique<pike::HttpClient>(std::move(created));
    }
    return owned_http.get();
  }

  std::vector<McpRoot> ResolveRoots() const {
    const std::string effective =
        workspace_root.has_value()
            ? *workspace_root
            : (pipeline != nullptr ? pipeline->WorkspaceRoot() : std::string{});
    if (auto root = MakeMcpWorkspaceRoot(effective); root.has_value()) {
      return {std::move(*root)};
    }
    return {};
  }

  Result<pike::AsyncOp> StartServerClient(
      pike::EventLoop& loop, ServerEntry& entry,
      std::move_only_function<void(McpResult<void>)> on_started) {
    const auto weak = lifetime.Weak();
    ServerEntry* entry_ptr = &entry;
    std::vector<McpRoot> roots = ResolveRoots();
    McpNotificationHandler on_notif = [weak,
                                       entry_ptr](const McpIncoming& frame) {
      if (Impl* self = weak.Get()) {
        self->HandleServerNotification(entry_ptr, frame);
      }
    };
    if (entry.def.transport == McpTransport::kStdio) {
      auto started = StartMcpStdioClient(loop, entry.def.stdio,
                                         std::move(on_started), on_elicitation,
                                         std::move(roots), std::move(on_notif));
      if (Impl* self = weak.Get();
          self != nullptr && self->ContainsEntry(entry_ptr)) {
        entry_ptr->client = std::move(started.client);
      } else {
        started.op.Cancel();
      }
      return std::move(started.op);
    }
    PIKE_ASSIGN_OR_RETURN(pike::HttpClient * http, EnsureHttpClient(loop));
    const std::string server_name = entry.def.http.name;
    const bool allow_host_refresh =
        entry.def.scope == McpConfigScope::kExplicit &&
        !entry.def.http.oauth.has_value() && static_cast<bool>(on_auth_refresh);
    McpAuthRefreshCallback refresh_hook =
        allow_host_refresh ? on_auth_refresh : McpAuthRefreshCallback{};
    McpHeadersUpdatedCallback on_hdrs =
        allow_host_refresh
            ? McpHeadersUpdatedCallback{[weak, entry_ptr](
                                            std::vector<std::pair<std::string,
                                                                  std::string>>
                                                hdrs) {
                if (Impl* self = weak.Get();
                    self != nullptr && self->ContainsEntry(entry_ptr)) {
                  entry_ptr->def.http.headers = std::move(hdrs);
                }
              }}
            : McpHeadersUpdatedCallback{};
    McpOAuthSession::AuthorizationPresenter presenter =
        on_oauth ? McpOAuthSession::AuthorizationPresenter{[server_name,
                                                            cb = on_oauth](
                                                               std::string_view
                                                                   url) {
          cb(server_name, url);
        }}
                 : McpOAuthSession::AuthorizationPresenter{};
    auto started = StartMcpHttpClient(
        loop, *http, entry.def.http, std::move(presenter),
        std::move(on_started), on_elicitation, std::move(refresh_hook),
        std::move(on_hdrs), std::move(roots), {}, std::move(on_notif));
    if (Impl* self = weak.Get();
        self != nullptr && self->ContainsEntry(entry_ptr)) {
      entry_ptr->client = std::move(started.client);
    } else {
      started.op.Cancel();
    }
    return std::move(started.op);
  }

  Status RegisterConnectedServer(ServerEntry& entry) {
    const Status reg = RegisterServerTools(
        *pipeline, *entry.client, entry.def, artifacts_dir,
        entry.registered_tools, MakeCallResultObserver(&entry));
    ForgetMissingTools(entry);
    if (!reg.has_value()) {
      entry.snapshot.state = McpServerState::kFailed;
      entry.snapshot.error_message = reg.error().message;
      entry.client.reset();
      return reg;
    }
    entry.snapshot.state = McpServerState::kConnected;
    entry.snapshot.tool_names = entry.registered_tools;
    entry.snapshot.tool_count = entry.registered_tools.size();
    entry.snapshot.has_resources = entry.client->HasResources();
    entry.snapshot.summary =
        McpServerSummary(entry.def.description, entry.client->Instructions());
    entry.snapshot.error_message.clear();
    entry.snapshot.authorization_url.clear();
    return Ok();
  }

  static void RecordStartFailure(ServerEntry& entry,
                                 const McpProtocolError& err) {
    const bool is_http = entry.def.transport == McpTransport::kHttp;
    entry.snapshot.state = (is_http && err.kind == McpErrorKind::kAuthRequired)
                               ? McpServerState::kNeedsAuth
                               : McpServerState::kFailed;
    entry.snapshot.error_message = err.ToError().message;
    if (is_http) entry.snapshot.authorization_url = err.authorization_url;
    entry.client.reset();
  }

  void UnregisterResourceTools() noexcept {
    if (pipeline != nullptr) {
      for (const auto& n : suspended_resources) pipeline->UnregisterTool(n);
      for (const std::string& n : resource_tools) {
        (void)pipeline->UnregisterTool(n);
      }
    }
    resource_tools.clear();
    suspended_resources.clear();
  }

  void SuspendServerTools(ServerEntry& entry) {
    if (entry.registered_tools.empty()) return;
    for (const auto& name : entry.registered_tools) pipeline->SuspendTool(name);
    entry.suspended_tools = std::exchange(entry.registered_tools, {});
    entry.snapshot.tool_names.clear();
    entry.snapshot.tool_count = 0;
  }
  void ForgetMissingTools(ServerEntry& entry) {
    for (const auto& name : entry.suspended_tools)
      if (!std::ranges::contains(entry.registered_tools, name))
        pipeline->UnregisterTool(name);
    entry.suspended_tools.clear();
  }
  void UnregisterServerTools(ServerEntry& entry) noexcept {
    if (pipeline != nullptr) {
      for (const std::string& n : entry.registered_tools) {
        (void)pipeline->UnregisterTool(n);
      }
    }
    entry.registered_tools.clear();
    if (pipeline) ForgetMissingTools(entry);
    entry.snapshot.tool_names.clear();
    entry.snapshot.tool_count = 0;
  }

  // Diagnostics are synchronous and may stop or destroy the host.
  bool RebuildResourceToolsAndAutoActivation() noexcept {
    if (pipeline == nullptr) return true;
    if (!resource_tools.empty()) {
      suspended_resources = std::exchange(resource_tools, {});
      for (const auto& name : suspended_resources) pipeline->SuspendTool(name);
    }
    bool has_deferred = false;
    bool has_codemode = false;
    std::vector<McpToolSource*> resource_sources;
    ToolExposure widest = ToolExposure::kHidden;
    for (const auto& ep : entries) {
      const ServerEntry& e = *ep;
      if (e.def.enabled) {
        const auto flags = InspectIndirectExposures(e, false);
        has_deferred |= flags.has_deferred;
        has_codemode |= flags.has_codemode;
      }
      if (e.snapshot.state != McpServerState::kConnected ||
          e.client == nullptr || !e.client->Running()) {
        continue;
      }
      if (e.def.exposure != ToolExposure::kHidden && e.client->HasResources()) {
        resource_sources.push_back(e.client.get());
        if (ExposureRank(e.def.exposure) > ExposureRank(widest)) {
          widest = e.def.exposure;
        }
      }
      for (const McpToolDescriptor& tool : e.client->Tools()) {
        const ToolExposure resolved_exp = ResolveMcpToolExposure(
            e.def.exposure, e.def.tool_exposure, tool.name);
        if (resolved_exp == ToolExposure::kDeferred) {
          has_deferred = true;
        } else if (e.def.enabled && resolved_exp == ToolExposure::kCodemode) {
          has_codemode = true;
        }
      }
    }
    if (!resource_sources.empty() && widest != ToolExposure::kHidden) {
      if (auto reg = RegisterMcpResourceTools(*event_loop, *pipeline,
                                              std::move(resource_sources),
                                              widest, artifacts_dir);
          reg.has_value()) {
        resource_tools = std::move(*reg);
        if (widest == ToolExposure::kDeferred) has_deferred = true;
        if (widest == ToolExposure::kCodemode) has_codemode = true;
      }
    }
    if (!resource_tools.empty()) {
      suspended_resources.clear();
    } else if (!suspended_resources.empty() &&
               std::ranges::none_of(entries, [](const auto& e) {
                 return e->snapshot.state == McpServerState::kConnecting;
               })) {
      UnregisterResourceTools();
    }
    pipeline->ApplyMcpAutoActivation(
        has_deferred,
        /*auto_enable_codemode=*/auto_enable_codemode && has_codemode);
    const auto active = pipeline->ActiveToolNames();
    const bool unreachable = (has_deferred || has_codemode) &&
                             std::ranges::none_of(active, [](const auto& name) {
                               return name == "codemode" ||
                                      name == "tool_search" ||
                                      name == "tool_call";
                             });
    const bool warn = unreachable && !warned_unreachable;
    warned_unreachable = unreachable;
    if (!warn) return true;
    const auto weak = lifetime.Weak();
    NotifyDiagnostic(
        "MCP discovery unavailable. Neither codemode nor tool_search is "
        "active.");
    return weak.Alive();
  }

  // Starts (or restarts) a single ServerEntry asynchronously without affecting
  // any sibling servers. Fires `on_done` once settled (may run synchronously).
  void StartEntryConnect(ServerEntry& entry,
                         std::move_only_function<void(Status)> on_done) {
    CancelEntryRefresh(entry);
    entry.connect_slot.Cancel();
    if (entry.def.enabled) {
      MarkConnecting(entry);
      SuspendServerTools(entry);
    } else {
      UnregisterServerTools(entry);
    }
    entry.client.reset();
    entry.snapshot.error_message.clear();
    entry.snapshot.authorization_url.clear();
    entry.snapshot.has_resources = false;
    entry.snapshot.enabled = entry.def.enabled;
    entry.snapshot.exposure = entry.def.exposure;
    entry.snapshot.scope = entry.def.scope;
    entry.snapshot.source_path = entry.def.source_path;
    entry.snapshot.override_path = entry.def.override_path;
    entry.snapshot.transport = entry.def.transport;
    entry.snapshot.summary = McpServerSummary(entry.def.description, {});

    if (!entry.def.enabled) {
      entry.snapshot.state = McpServerState::kDisabled;
      if (on_done) on_done(Ok());
      return;
    }

    if (entry.def.transport == McpTransport::kHttp) {
      if (auto http = EnsureHttpClient(*event_loop); !http.has_value()) {
        entry.snapshot.state = McpServerState::kFailed;
        entry.snapshot.error_message = http.error().message;
        if (on_done) on_done(std::unexpected(std::move(http.error())));
        return;
      }
    }

    const std::uint64_t gen = entry.connect_slot.Begin();
    const auto weak = lifetime.Weak();
    ServerEntry* entry_ptr = &entry;
    auto started = StartServerClient(
        *event_loop, entry,
        [weak, entry_ptr, gen,
         on_done = std::move(on_done)](McpResult<void> outcome) mutable {
          // Move completion callback to stack before any mutation or Stop()
          // that could destroy the owning client/lambda mid-call.
          auto done = std::move(on_done);
          Impl* self = weak.Get();
          if (self == nullptr || !self->ContainsEntry(entry_ptr) ||
              !entry_ptr->connect_slot.IsCurrent(gen)) {
            if (done) {
              done(Fail(ErrorCode::kCancelled, "Operation aborted"));
            }
            return;
          }
          entry_ptr->connect_slot.Clear(gen);
          if (!outcome.has_value()) {
            RecordStartFailure(*entry_ptr, outcome.error());
            pike::Error err = outcome.error().ToError();
            self->NotifyStateChanged();
            if (done) done(std::unexpected(std::move(err)));
            return;
          }
          const Status reg = self->RegisterConnectedServer(*entry_ptr);
          if (!reg.has_value()) {
            self->NotifyStateChanged();
            if (done) done(reg);
            return;
          }
          if (self->RebuildResourceToolsAndAutoActivation())
            self->NotifyStateChanged();
          if (done)
            done(weak.Alive()
                     ? Ok()
                     : Fail(ErrorCode::kCancelled, "Operation aborted"));
        });
    if (!started.has_value()) {
      if (Impl* self = weak.Get(); self != nullptr &&
                                   self->ContainsEntry(entry_ptr) &&
                                   entry_ptr->connect_slot.IsCurrent(gen)) {
        entry_ptr->connect_slot.Clear(gen);
        entry_ptr->snapshot.state = McpServerState::kFailed;
        entry_ptr->snapshot.error_message = started.error().message;
        self->NotifyStateChanged();
      }
      return;
    }
    if (Impl* self = weak.Get(); self != nullptr &&
                                 self->ContainsEntry(entry_ptr) &&
                                 entry_ptr->connect_slot.IsCurrent(gen)) {
      entry_ptr->connect_slot.AttachOp(gen, std::move(*started));
    } else {
      started->Cancel();
    }
  }

  void StopEntries() noexcept {
    auto ops = std::move(active_ops);
    active_ops.clear();
    for (auto& [id, cancel] : ops) {
      (void)id;
      if (cancel) cancel();
    }
    auto old_entries = std::move(entries);
    entries.clear();
    for (auto& ep : old_entries) {
      CancelEntryRefresh(*ep);
      ep->connect_slot.Cancel();
    }
    UnregisterResourceTools();
    if (pipeline != nullptr) {
      for (auto& ep : old_entries) UnregisterServerTools(*ep);
    }
    old_entries.clear();
  }

  struct BatchState {
    std::size_t remaining{0};
    bool done{false};
    pike::OpId op{0};
    std::uint64_t track_id{0};
    pike::EventLoop* loop{nullptr};
    std::move_only_function<void(Status)> on_complete{};
    std::vector<ServerEntry*> launched{};
  };

  // Reports a batch already marked `done`. The callback may own the host, so
  // nothing may touch the host afterwards.
  static void ReportBatch(const std::shared_ptr<BatchState>& batch, Status st) {
    auto cb = std::move(batch->on_complete);
    const pike::OpId op_id = batch->op;
    pike::EventLoop* loop_ptr = batch->loop;
    if (cb) cb(std::move(st));
    if (op_id != 0) loop_ptr->Complete(op_id);
  }

  static void SettleBatch(const pike::WeakHandle<Impl>& weak,
                          const std::shared_ptr<BatchState>& batch, Status st) {
    if (batch->done) return;
    batch->done = true;
    if (Impl* cur = weak.Get()) {
      cur->RemoveActiveOp(batch->track_id);
    }
    ReportBatch(batch, std::move(st));
  }

  static void CancelBatch(const pike::WeakHandle<Impl>& weak,
                          const std::shared_ptr<BatchState>& batch) {
    if (batch->done) return;
    batch->done = true;
    if (Impl* live = weak.Get()) {
      live->RemoveActiveOp(batch->track_id);
      for (ServerEntry* ep : batch->launched) {
        if (Impl* cur = weak.Get(); cur != nullptr && cur->ContainsEntry(ep)) {
          ep->connect_slot.Cancel();
          cur = weak.Get();
          if (cur != nullptr && cur->ContainsEntry(ep) &&
              ep->snapshot.state == McpServerState::kConnecting) {
            // Not published: cancelling leaves the Read Model as it is until
            // the next MCP change.
            ep->snapshot.state = McpServerState::kFailed;
            ep->snapshot.error_message = "Connection cancelled";
          }
        }
      }
      if (Impl* cur = weak.Get()) {
        cur->RebuildResourceToolsAndAutoActivation();
      }
    }
    ReportBatch(batch, Fail(ErrorCode::kCancelled, "Operation aborted"));
  }

  static void CompleteBatchEntry(const pike::WeakHandle<Impl>& weak,
                                 const std::shared_ptr<BatchState>& batch,
                                 bool batch_fail_fast, Status st) {
    if (batch->done) return;
    if (!st.has_value() && batch_fail_fast) {
      // `Stop` cancels the servers still connecting, and their callbacks
      // re-enter here. Marking the batch done first keeps them from reporting
      // it, which could destroy the host while `Stop` is still running.
      batch->done = true;
      if (Impl* live = weak.Get()) {
        live->RemoveActiveOp(batch->track_id);
        live->Stop();
      }
      ReportBatch(batch, std::move(st));
      return;
    }
    if (batch->remaining > 0) --batch->remaining;
    if (batch->remaining == 0) {
      if (Impl* live = weak.Get()) {
        live->RebuildResourceToolsAndAutoActivation();
      }
      SettleBatch(weak, batch,
                  weak.Alive()
                      ? Ok()
                      : Fail(ErrorCode::kCancelled, "Operation aborted"));
    }
  }

  pike::AsyncOp LaunchEntryBatch(
      std::vector<ServerEntry*> targets, bool batch_fail_fast,
      std::move_only_function<void(Status)> on_complete) {
    pike::EventLoop& lp = *event_loop;
    if (targets.empty()) {
      const bool alive = RebuildResourceToolsAndAutoActivation();
      return detail::CompleteNow<Status>(
          lp, on_complete,
          alive ? Ok() : Fail(ErrorCode::kCancelled, "Operation aborted"));
    }

    auto batch = std::make_shared<BatchState>();
    batch->remaining = targets.size();
    batch->op = lp.CreateOp();
    batch->track_id = next_op_id++;
    batch->loop = &lp;
    batch->on_complete = std::move(on_complete);
    batch->launched = std::move(targets);

    const auto weak = lifetime.Weak();
    for (ServerEntry* ep : batch->launched) {
      Impl* cur = weak.Get();
      if (cur == nullptr || batch->done) break;
      if (!cur->ContainsEntry(ep)) {
        CompleteBatchEntry(weak, batch, /*batch_fail_fast=*/false, Ok());
        continue;
      }
      cur->StartEntryConnect(
          *ep, [weak, batch, batch_fail_fast](Status st) mutable {
            auto batch_ref = std::move(batch);
            CompleteBatchEntry(weak, batch_ref, batch_fail_fast, std::move(st));
          });
    }

    if (!batch->done && !weak.Alive()) {
      SettleBatch(weak, batch,
                  Fail(ErrorCode::kCancelled, "Operation aborted"));
    }
    if (batch->done) {
      return pike::AsyncOp{.op = batch->op};
    }

    auto shared_cancel = std::make_shared<std::move_only_function<void()>>(
        [weak, batch]() { CancelBatch(weak, batch); });
    auto run_cancel = [shared_cancel]() {
      if (auto fn = std::move(*shared_cancel)) fn();
    };
    if (Impl* cur = weak.Get()) {
      cur->TrackActiveOp(batch->track_id, run_cancel);
    }
    return pike::AsyncOp{
        .op = batch->op,
        .cancel = std::move(run_cancel),
    };
  }

  Status ValidateReconcileOps(
      const std::vector<McpReconcileOp>& operations) const {
    for (const McpReconcileOp& op : operations) {
      if (op.kind == McpReconcileOpKind::kUpsert) {
        const std::string& name =
            !op.server.Name().empty() ? op.server.Name() : op.server_name;
        if (!IsPortableMcpServerName(name)) {
          return Fail(
              ErrorCode::kInvalidArgument,
              "MCP server name '" + name + "' must match [A-Za-z0-9_-]{1,64}");
        }
        const std::string ns = McpNamespace(name);
        for (const auto& ep : entries) {
          if (ep->def.Name() != name && McpNamespace(ep->def.Name()) == ns) {
            return Fail(ErrorCode::kInvalidArgument,
                        "MCP server '" + name + "' collides on namespace '" +
                            ns + "' with '" + ep->def.Name() + "'");
          }
        }
      } else if (op.kind == McpReconcileOpKind::kReconnect &&
                 !op.server_name.empty()) {
        if (FindEntryByName(op.server_name) == nullptr) {
          return Fail(ErrorCode::kNotFound,
                      "unknown MCP server '" + op.server_name + "'");
        }
      }
    }
    return Ok();
  }

  bool ApplyReconcileOp(McpReconcileOp& op,
                        std::vector<ServerEntry*>& to_connect,
                        bool force_explicit_scope) {
    auto queue_connect = [&](ServerEntry* ep) {
      if (std::ranges::find(to_connect, ep) == to_connect.end()) {
        to_connect.push_back(ep);
      }
    };

    switch (op.kind) {
      case McpReconcileOpKind::kRemove: {
        const std::string target = op.server_name;
        auto it = std::ranges::find_if(
            entries, [&](const auto& ep) { return ep->def.Name() == target; });
        if (it == entries.end()) {
          return false;
        }
        auto removed = std::move(*it);
        entries.erase(it);
        std::erase(to_connect, removed.get());
        CancelEntryRefresh(*removed);
        removed->connect_slot.Cancel();
        UnregisterServerTools(*removed);
        removed->client.reset();
        return true;
      }
      case McpReconcileOpKind::kReconnect: {
        bool mutated = false;
        if (op.server_name.empty()) {
          for (auto& ep : entries) {
            if (ep->def.enabled) {
              queue_connect(ep.get());
              mutated = true;
            }
          }
        } else if (ServerEntry* ep = FindEntryByName(op.server_name)) {
          queue_connect(ep);
          mutated = true;
        }
        return mutated;
      }
      case McpReconcileOpKind::kUpsert: {
        McpServerDefinition def = std::move(op.server);
        if (def.Name().empty() && !op.server_name.empty()) {
          if (def.transport == McpTransport::kStdio) {
            def.stdio.name = op.server_name;
          } else {
            def.http.name = op.server_name;
          }
        }
        if (force_explicit_scope) {
          def.scope = McpConfigScope::kExplicit;
          def.source_path.clear();
          def.override_path.clear();
        }
        const std::string name = def.Name();

        ServerEntry* existing = FindEntryByName(name);
        if (existing == nullptr) {
          auto entry = std::make_unique<ServerEntry>();
          entry->def = std::move(def);
          entry->snapshot = MakeBaseSnapshot(entry->def);
          ServerEntry* ptr = entry.get();
          entries.push_back(std::move(entry));
          if (ptr->def.enabled) queue_connect(ptr);
          return true;
        }
        if (ServerDefsEqual(existing->def, def) &&
            (existing->snapshot.state == McpServerState::kConnected ||
             !existing->def.enabled)) {
          return false;
        }
        if (ServerTransportEqual(existing->def, def) &&
            existing->snapshot.state == McpServerState::kConnected &&
            existing->client != nullptr && existing->client->Running()) {
          ApplyPolicyOnlyUpdate(*existing, def);
          return true;
        }
        if (def.enabled) MarkConnecting(*existing);
        existing->def = std::move(def);
        if (existing->def.enabled) {
          existing->snapshot.enabled = true;
          queue_connect(existing);
        } else {
          CancelEntryRefresh(*existing);
          existing->connect_slot.Cancel();
          UnregisterServerTools(*existing);
          existing->client.reset();
          existing->snapshot = MakeBaseSnapshot(existing->def);
        }
        return true;
      }
    }
    return false;
  }

  pike::AsyncOp RunReconcileOps(
      std::vector<McpReconcileOp> operations, bool force_explicit_scope,
      bool validate_ops, std::move_only_function<void(Status)> on_complete) {
    pike::EventLoop& lp = *event_loop;
    const auto weak = lifetime.Weak();

    if (validate_ops) {
      if (const Status valid = ValidateReconcileOps(operations);
          !valid.has_value()) {
        return detail::CompleteNow<Status>(lp, on_complete,
                                           std::unexpected(valid.error()));
      }
    }

    std::vector<ServerEntry*> to_connect;
    bool state_mutated = false;
    for (McpReconcileOp& op : operations) {
      if (ApplyReconcileOp(op, to_connect, force_explicit_scope)) {
        state_mutated = true;
      }
    }

    if (!RebuildResourceToolsAndAutoActivation()) {
      if (on_complete)
        on_complete(Fail(ErrorCode::kCancelled, "Operation aborted"));
      return {};
    }
    if (to_connect.empty()) {
      if (state_mutated) {
        NotifyStateChanged();
        if (!weak.Alive()) {
          if (on_complete) {
            on_complete(Fail(ErrorCode::kCancelled, "Operation aborted"));
          }
          return {};
        }
      }
      return detail::CompleteNow<Status>(lp, on_complete, Ok());
    }

    if (state_mutated) {
      NotifyStateChanged();
      if (!weak.Alive()) {
        if (on_complete) {
          on_complete(Fail(ErrorCode::kCancelled, "Operation aborted"));
        }
        return {};
      }
    }

    auto done_cb = std::make_shared<std::move_only_function<void(Status)>>(
        std::move(on_complete));

    return LaunchEntryBatch(
        std::move(to_connect), /*batch_fail_fast=*/false,
        [weak, done_cb](Status st) mutable {
          auto cb = std::move(*done_cb);
          if (!cb) return;
          if (!st.has_value()) {
            cb(std::unexpected(std::move(st.error())));
            return;
          }
          Impl* live = weak.Get();
          if (live == nullptr) {
            cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
            return;
          }
          live->NotifyStateChanged();
          if (!weak.Alive()) {
            cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
            return;
          }
          cb(Ok());
        });
  }

  void Stop() noexcept {
    lifetime.Invalidate();
    auto waiters = std::move(namespace_waiters);
    namespace_waiters.clear();
    for (NamespaceWaiter& w : waiters) {
      if (w.on_done) w.on_done(false);
    }
    if (pipeline != nullptr) {
      pipeline->SetPendingNamespaceHooks({}, {});
    }
    StopEntries();
    pipeline = nullptr;
    if (owned_http &&
        (owned_http->Tracing() || owned_http->InFlightCount() == 0)) {
      owned_http.reset();
    }
  }
};

McpHost::McpHost() noexcept = default;
McpHost::McpHost(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
McpHost::~McpHost() = default;
McpHost::McpHost(McpHost&&) noexcept = default;

McpHost& McpHost::operator=(McpHost&& other) noexcept {
  if (this != &other) {
    Stop();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

McpHost McpHost::Create(pike::EventLoop& loop, ToolPipeline& pipeline,
                        StartOptions options) {
  auto impl = std::make_unique<Impl>();
  impl->pipeline = &pipeline;
  impl->event_loop = &loop;
  impl->shared_http = options.shared_http;
  impl->on_oauth = std::move(options.on_oauth);
  impl->on_auth_refresh = std::move(options.on_auth_refresh);
  impl->on_state_changed = std::move(options.on_state_changed);
  impl->on_diagnostic = std::move(options.on_diagnostic);
  impl->on_elicitation = std::move(options.on_elicitation);
  impl->workspace_root = std::move(options.workspace_root);
  impl->artifacts_dir = std::move(options.artifacts_dir);
  impl->fail_fast = options.fail_fast;
  const auto weak = impl->lifetime.Weak();
  pipeline.SetPendingNamespaceHooks(
      [weak]() -> std::vector<std::string> {
        const Impl* cur = weak.Get();
        return cur != nullptr ? cur->ListConnectingNamespaces()
                              : std::vector<std::string>{};
      },
      [weak](
          std::string_view ns,
          std::move_only_function<void(bool ready)> on_done) -> pike::AsyncOp {
        Impl* cur = weak.Get();
        if (cur == nullptr) {
          if (on_done) on_done(false);
          return {};
        }
        return cur->WaitForNamespace(ns, std::move(on_done));
      });
  return McpHost{std::move(impl)};
}

pike::AsyncOp McpHost::StartInitialServers(
    const McpConfig& config,
    std::move_only_function<void(Status)> on_complete) {
  if (!impl_ || impl_->pipeline == nullptr || impl_->event_loop == nullptr) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
    }
    return {};
  }
  Impl& impl = *impl_;
  const auto weak = impl.lifetime.Weak();

  impl.StopEntries();
  impl.auto_enable_codemode = config.auto_enable_codemode;
  std::vector<Impl::ServerEntry*> enabled_targets;
  for (const McpServerDefinition& server : config.servers) {
    auto entry = std::make_unique<Impl::ServerEntry>();
    entry->def = server;
    entry->snapshot = MakeBaseSnapshot(server);
    if (server.enabled) enabled_targets.push_back(entry.get());
    impl.entries.push_back(std::move(entry));
  }

  // Configure discovery before any background connection completes.
  if (!impl.RebuildResourceToolsAndAutoActivation()) {
    if (on_complete)
      on_complete(Fail(ErrorCode::kCancelled, "Operation aborted"));
    return {};
  }

  // Project initial `connecting` / `disabled` states immediately.
  impl.NotifyStateChanged();
  if (!weak.Alive()) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kCancelled, "Operation aborted"));
    }
    return {};
  }
  return impl.LaunchEntryBatch(std::move(enabled_targets), impl.fail_fast,
                               std::move(on_complete));
}

pike::AsyncOp McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                             const McpConfig& config, StartCallback on_complete,
                             StartOptions options) {
  auto host = std::make_shared<McpHost>(
      McpHost::Create(loop, pipeline, std::move(options)));
  auto cb = std::make_shared<StartCallback>(std::move(on_complete));
  return host->StartInitialServers(config, [host, cb](Status st) mutable {
    auto done = std::move(*cb);
    if (!done) return;
    if (!st.has_value()) {
      host->Stop();
      done(std::unexpected(std::move(st.error())));
      return;
    }
    done(std::move(*host));
  });
}

pike::AsyncOp McpHost::StartFromEnv(pike::EventLoop& loop,
                                    ToolPipeline& pipeline,
                                    StartCallback on_complete,
                                    StartOptions options) {
  auto config = options.config_options != nullptr
                    ? LoadMcpConfig(*options.config_options)
                    : LoadMcpConfig();
  if (!config.has_value()) {
    return detail::CompleteNow<Result<McpHost>>(
        loop, on_complete, std::unexpected(std::move(config.error())));
  }
  return Start(loop, pipeline, *config, std::move(on_complete),
               std::move(options));
}

pike::AsyncOp McpHost::StartAuthenticateHttpServer(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    std::move_only_function<void(Status)> on_complete,
    std::function<void(std::string_view)> authorization_presenter,
    McpOAuthRedirectUrlProvider redirect_url_provider) {
  auto run =
      [](pike::EventLoop& lp, pike::HttpClient& tr, McpHttpServerConfig cfg,
         std::function<void(std::string_view)> presenter,
         McpOAuthRedirectUrlProvider url_provider) -> pike::Task<Status> {
    std::unique_ptr<McpToolSource> client;
    auto res = co_await pike::AwaitAsyncOp<McpResult<void>>(
        [&lp, &tr, &client, cfg = std::move(cfg),
         presenter = std::move(presenter),
         url_provider = std::move(url_provider)](auto cb) mutable {
          auto started = StartMcpHttpClient(
              lp, tr, std::move(cfg), std::move(presenter), std::move(cb), {},
              {}, {}, {}, std::move(url_provider));
          client = std::move(started.client);
          return std::move(started.op);
        });
    if (client) client->Stop();
    if (!res.has_value()) co_return std::unexpected(res.error().ToError());
    co_return Ok();
  };
  return detail::LaunchCancelableTask<Status>(
      loop,
      run(loop, transport, std::move(config),
          std::move(authorization_presenter), std::move(redirect_url_provider)),
      std::move(on_complete), []() -> Status {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

Result<bool> McpHost::RemoveOAuthCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  return McpOAuthSession::RemoveCredential(server_url,
                                           std::move(credential_store_path));
}

void McpHost::Stop() noexcept {
  if (impl_) impl_->Stop();
}

bool McpHost::HasPendingDeclarations() const {
  if (!impl_ || !impl_->pipeline) return false;
  for (const auto& entry : impl_->entries) {
    if (entry->snapshot.state != McpServerState::kConnecting) continue;
    if (impl_->pipeline->MayDeclareMcpTools(entry->def)) return true;
  }
  return false;
}

std::size_t McpHost::ServerCount() const noexcept {
  if (!impl_) return 0;
  return static_cast<std::size_t>(
      std::ranges::count_if(impl_->entries, [](const auto& ep) {
        return ep->snapshot.state == McpServerState::kConnected;
      }));
}

std::size_t McpHost::ToolCount() const noexcept {
  if (!impl_) return 0;
  std::size_t count = impl_->resource_tools.size();
  for (const auto& ep : impl_->entries) count += ep->registered_tools.size();
  return count;
}

std::vector<McpServerSnapshot> McpHost::ServerSnapshots() const {
  std::vector<McpServerSnapshot> out;
  if (!impl_) return out;
  out.reserve(impl_->entries.size());
  for (const auto& ep : impl_->entries) out.push_back(ep->snapshot);
  return out;
}

bool McpHost::IsReplacingConnection() const {
  return impl_ && std::ranges::any_of(impl_->entries, [](const auto& ep) {
           return Impl::ReplacedListing(*ep) != nullptr;
         });
}

std::string McpHost::RenderMcpServersSection() const {
  return impl_ ? impl_->RenderMcpServersSection() : std::string{};
}

std::optional<std::string> McpHost::ServerHttpUrl(
    std::string_view server_name) const {
  if (!impl_) return std::nullopt;
  for (const auto& ep : impl_->entries) {
    const auto& e = *ep;
    if (e.def.Name() == server_name && e.def.transport == McpTransport::kHttp) {
      return e.def.http.url;
    }
  }
  return std::nullopt;
}

Status McpHost::SetServerExposure(std::string_view server_name,
                                  ToolExposure exposure) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (auto& ep : impl_->entries) {
    auto& e = *ep;
    if (e.def.Name() != server_name) continue;
    if (e.def.exposure == exposure) return Ok();
    e.def.exposure = exposure;
    e.snapshot.exposure = exposure;
    if (e.client != nullptr && e.client->Running()) {
      const auto& raw_tools = e.client->Tools();
      for (std::size_t i = 0;
           i < e.registered_tools.size() && i < raw_tools.size(); ++i) {
        (void)impl_->pipeline->UpdateToolExposure(
            e.registered_tools[i],
            ResolveMcpToolExposure(exposure, e.def.tool_exposure,
                                   raw_tools[i].name));
      }
    }
    if (!impl_->RebuildResourceToolsAndAutoActivation())
      return Fail(ErrorCode::kCancelled, "Operation aborted");
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

Status McpHost::DisableServer(std::string_view server_name) {
  if (!impl_) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (auto& ep : impl_->entries) {
    auto& e = *ep;
    if (e.def.Name() != server_name) continue;
    Impl::CancelEntryRefresh(e);
    e.connect_slot.Cancel();
    impl_->UnregisterServerTools(e);
    e.client.reset();
    e.def.enabled = false;
    e.snapshot.enabled = false;
    e.snapshot.state = McpServerState::kDisabled;
    e.snapshot.has_resources = false;
    e.snapshot.error_message.clear();
    e.snapshot.authorization_url.clear();
    if (!impl_->RebuildResourceToolsAndAutoActivation())
      return Fail(ErrorCode::kCancelled, "Operation aborted");
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

pike::AsyncOp McpHost::StartReconnect(
    pike::EventLoop& loop, std::string_view server_name,
    std::move_only_function<void(Status)> on_complete,
    bool enable_if_disabled) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
  }
  std::vector<Impl::ServerEntry*> targets;
  for (auto& ep : impl_->entries) {
    auto& e = *ep;
    if (!server_name.empty()) {
      if (e.def.Name() == server_name) {
        if (enable_if_disabled) {
          e.def.enabled = true;
          e.snapshot.enabled = true;
        }
        targets.push_back(ep.get());
        break;
      }
    } else if (e.def.enabled) {
      targets.push_back(ep.get());
    }
  }
  if (!server_name.empty() && targets.empty()) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kNotFound,
             "unknown MCP server '" + std::string{server_name} + "'"));
  }
  if (targets.empty()) {
    return detail::CompleteNow<Status>(loop, on_complete, Ok());
  }
  impl_->event_loop = &loop;
  return impl_->LaunchEntryBatch(std::move(targets), /*batch_fail_fast=*/false,
                                 std::move(on_complete));
}

pike::AsyncOp McpHost::StartReconcile(
    std::vector<McpReconcileOp> operations,
    std::move_only_function<void(Status)> on_complete) {
  if (!impl_ || impl_->pipeline == nullptr || impl_->event_loop == nullptr) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
    }
    return {};
  }
  return impl_->RunReconcileOps(std::move(operations),
                                /*force_explicit_scope=*/true,
                                /*validate_ops=*/true, std::move(on_complete));
}

pike::AsyncOp McpHost::StartReconcileConfig(
    const McpConfig& config,
    std::move_only_function<void(Status)> on_complete) {
  if (!impl_ || impl_->pipeline == nullptr || impl_->event_loop == nullptr) {
    if (on_complete) {
      on_complete(Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
    }
    return {};
  }
  impl_->auto_enable_codemode = config.auto_enable_codemode;
  std::vector<McpReconcileOp> ops;
  ops.reserve(impl_->entries.size() + config.servers.size());
  for (const auto& ep : impl_->entries) {
    const std::string& cur_name = ep->def.Name();
    const bool kept = std::ranges::any_of(
        config.servers, [&](const auto& d) { return d.Name() == cur_name; });
    if (!kept) {
      ops.push_back(McpReconcileOp{
          .kind = McpReconcileOpKind::kRemove,
          .server_name = cur_name,
      });
    }
  }
  for (const McpServerDefinition& srv : config.servers) {
    ops.push_back(McpReconcileOp{
        .kind = McpReconcileOpKind::kUpsert,
        .server_name = srv.Name(),
        .server = srv,
    });
  }
  return impl_->RunReconcileOps(std::move(ops),
                                /*force_explicit_scope=*/false,
                                /*validate_ops=*/false, std::move(on_complete));
}

}  // namespace pike::tools
