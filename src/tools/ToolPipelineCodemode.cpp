#include "ToolPipelineImpl.hpp"

#include "BashOutput.hpp"
#include "BuiltinFileTools.hpp"
#include "BuiltinSearchTools.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/ImageUtils.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {

namespace {

pike::Result<std::string> WriteTempOutputFile(std::string_view prefix,
                                              std::string_view extension,
                                              std::string_view data) {
  std::string path;
  const int fd = detail::CreateTrackedTempFile(prefix, extension, path);
  if (fd < 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"cannot create temp file: "} + std::strerror(errno));
  }
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      detail::RemoveTrackedSpillFile(path);
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"cannot write temp file: "} + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return path;
}

std::string ImageExtensionForMime(std::string_view mime) {
  if (mime == "image/png") return ".png";
  if (mime == "image/jpeg") return ".jpg";
  if (mime == "image/gif") return ".gif";
  if (mime == "image/webp") return ".webp";
  return ".bin";
}

std::string SerializeStoreDeltaJson(const CodemodeStoreWrites& writes) {
  std::string out = "{\"set\":{";
  for (std::size_t i = 0; i < writes.set_json.size(); ++i) {
    if (i > 0) out.push_back(',');
    detail::AppendJsonEscaped(out, writes.set_json[i].first);
    out.push_back(':');
    out += writes.set_json[i].second;
  }
  out += "},\"delete\":[";
  for (std::size_t i = 0; i < writes.deleted_keys.size(); ++i) {
    if (i > 0) out.push_back(',');
    detail::AppendJsonEscaped(out, writes.deleted_keys[i]);
  }
  out += "]}";
  return out;
}

std::string TruncateCodemodeText(const std::string& combined_text,
                                 std::size_t char_budget) {
  const std::size_t orig_tokens =
      (combined_text.size() + detail::kCharsPerToken - 1) /
      detail::kCharsPerToken;
  const std::size_t line_count =
      static_cast<std::size_t>(
          std::count(combined_text.begin(), combined_text.end(), '\n')) +
      1;
  const std::size_t head_chars = char_budget / 2;
  const std::size_t tail_chars = char_budget - head_chars;
  const std::size_t removed_chars =
      combined_text.size() - head_chars - tail_chars;
  const std::size_t removed_tokens =
      (removed_chars + detail::kCharsPerToken - 1) / detail::kCharsPerToken;
  const std::string head = combined_text.substr(0, head_chars);
  const std::string tail =
      tail_chars > 0 ? combined_text.substr(combined_text.size() - tail_chars)
                     : std::string{};
  const auto spilled =
      WriteTempOutputFile("pike-codemode", ".txt", combined_text);
  std::string truncated =
      "Warning: truncated output (original token count: " +
      std::to_string(orig_tokens) +
      ")\nTotal output lines: " + std::to_string(line_count) + "\n\n" + head +
      "..." + std::to_string(removed_tokens) + " tokens truncated..." + tail;
  if (spilled.has_value()) {
    truncated += "\n\n[Full output: " + *spilled +
                 " (read with offset/limit)]\n[output truncated]\n";
  } else {
    truncated += "\n\n[output truncated]\n";
  }
  return truncated;
}

void AppendCodemodeImages(std::string& full_text,
                          const std::vector<pike::ai::ImageBlock>& images,
                          ToolOutcome& outcome) {
  if (images.empty()) {
    return;
  }
  outcome.content_blocks.push_back(pike::ai::TextBlock{.text = full_text});
  for (const pike::ai::ImageBlock& img : images) {
    std::string label;
    const auto decoded = pike::Base64Decode(img.data);
    if (decoded.has_value()) {
      const std::string ext = ImageExtensionForMime(img.mime_type);
      const auto saved = WriteTempOutputFile("pike-codemode", ext, *decoded);
      const std::string kind =
          img.mime_type + ", " + detail::FormatSize(decoded->size());
      if (saved.has_value()) {
        label = "[Image saved to " + *saved + " (" + kind + ")]";
      } else {
        label = "[Image (" + kind +
                ") could not be saved: " + saved.error().message + "]";
      }
    } else {
      label = "[Image (" + img.mime_type + ")]";
    }
    if (!full_text.empty() && full_text.back() != '\n') {
      full_text.push_back('\n');
    }
    full_text += label;
    outcome.content_blocks.push_back(pike::ai::TextBlock{.text = label});
    outcome.content_blocks.push_back(img);
  }
}

ToolOutcome FormatCodemodeSuccess(const ToolCallRequest& request,
                                  const detail::CodemodeArgs& args,
                                  const ToolPipeline::Config& config,
                                  CodemodeResult res, double wall_seconds) {
  std::vector<CodemodeOutputItem> items = std::move(res.output);
  if (res.has_value) {
    items.push_back(CodemodeOutputItem{
        .kind = CodemodeOutputItem::Kind::kText,
        .text = std::move(res.value),
    });
  }

  std::size_t total_text_items = 0;
  for (const CodemodeOutputItem& it : items) {
    if (it.kind == CodemodeOutputItem::Kind::kText) {
      ++total_text_items;
    }
  }

  std::vector<std::string> text_parts;
  std::vector<std::string> console_lines;
  std::vector<pike::ai::ImageBlock> images;
  std::size_t text_idx = 0;
  for (const CodemodeOutputItem& it : items) {
    if (it.kind == CodemodeOutputItem::Kind::kImage) {
      images.push_back(pike::ai::ImageBlock{
          .data = it.image_data,
          .mime_type = it.image_mime_type,
      });
    } else if (it.kind == CodemodeOutputItem::Kind::kConsole) {
      console_lines.push_back(it.text);
    } else {
      ++text_idx;
      if (total_text_items > 1) {
        text_parts.push_back("==> text " + std::to_string(text_idx) + "/" +
                             std::to_string(total_text_items) + " <==\n" +
                             it.text);
      } else {
        text_parts.push_back(it.text);
      }
    }
  }
  if (!console_lines.empty()) {
    std::string block = "<console_output>\n";
    for (std::size_t i = 0; i < console_lines.size(); ++i) {
      if (i > 0) block.push_back('\n');
      block += console_lines[i];
    }
    block += "\n</console_output>";
    text_parts.push_back(std::move(block));
  }

  std::string combined_text;
  for (std::size_t i = 0; i < text_parts.size(); ++i) {
    if (i > 0 && !combined_text.empty() && combined_text.back() != '\n') {
      combined_text.push_back('\n');
    }
    combined_text += text_parts[i];
  }

  // Apply max_output_tokens budget (pi default 10,000 tokens -> 40,000 chars)
  // AND config.codemode_max_output_bytes ceiling.
  const std::size_t max_tokens = args.options.max_output_tokens.value_or(
      detail::kDefaultCodemodeMaxOutputTokens);
  const std::size_t token_budget_chars =
      max_tokens <=
              (std::numeric_limits<std::size_t>::max() / detail::kCharsPerToken)
          ? max_tokens * detail::kCharsPerToken
          : std::numeric_limits<std::size_t>::max();
  const std::size_t char_budget =
      std::min(token_budget_chars, config.codemode_max_output_bytes);

  if (!combined_text.empty() && combined_text.size() > char_budget) {
    combined_text = TruncateCodemodeText(combined_text, char_budget);
  }

  const std::string header = std::format(
      "Script completed\nWall time {:.1f} seconds\nOutput:\n", wall_seconds);
  std::string full_text = header + combined_text;

  ToolOutcome outcome = detail::OkOutcome(request, {});
  AppendCodemodeImages(full_text, images, outcome);
  outcome.content = std::move(full_text);
  if (!res.store_writes.Empty()) {
    outcome.codemode_store_delta_json =
        SerializeStoreDeltaJson(res.store_writes);
  }
  return outcome;
}

CodemodeHostOutcome ToHostOutcome(ToolOutcome outcome, bool prefer_structured) {
  const bool use_structured =
      prefer_structured && outcome.structured_json.has_value();
  return CodemodeHostOutcome{
      .success = outcome.success,
      .content = std::move(outcome.content),
      .structured_json =
          use_structured ? std::move(*outcome.structured_json) : std::string{},
      .has_structured_json = use_structured,
      .error = std::move(outcome.error),
  };
}

// Renders a compact tool declaration for Codemode description / ALL_TOOLS /
// describeTool().
std::string RenderToolDeclaration(std::string_view name,
                                  std::string_view description,
                                  std::string_view parameters_json,
                                  std::string_view output_summary) {
  const std::string id = detail::ToCodemodeIdentifier(name);
  std::string out = "tools." + id + "(args) -> Promise<" +
                    std::string{output_summary} + ">\n";
  if (!description.empty()) {
    out.append(description.data(), description.size());
    out.push_back('\n');
  }
  if (!parameters_json.empty()) {
    out += "Parameters: ";
    out.append(parameters_json.data(), parameters_json.size());
  }
  return out;
}

struct CatalogEntry {
  std::string name{};
  std::string section{};
  std::size_t cost{0};
};

struct CatalogGroup {
  std::string ns_name{};
  std::string ns_desc{};
  std::vector<CatalogEntry> entries{};
};

std::unordered_set<std::string> SelectInlineCatalogTools(
    const std::vector<CatalogGroup*>& ordered, std::size_t budget) {
  std::vector<std::deque<const CatalogEntry*>> queues;
  queues.reserve(ordered.size());
  for (const CatalogGroup* grp : ordered) {
    std::vector<const CatalogEntry*> sorted;
    for (const CatalogEntry& e : grp->entries) {
      sorted.push_back(&e);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const CatalogEntry* a, const CatalogEntry* b) {
                return a->cost < b->cost;
              });
    queues.emplace_back(sorted.begin(), sorted.end());
  }

  std::unordered_set<std::string> shown;
  std::size_t remaining = budget;
  bool progress = true;
  while (progress) {
    progress = false;
    for (auto& q : queues) {
      if (q.empty()) continue;
      if (q.front()->cost > remaining) {
        q.clear();
        continue;
      }
      remaining -= q.front()->cost;
      shown.insert(q.front()->name);
      q.pop_front();
      progress = true;
    }
  }
  return shown;
}

void AppendInlineCatalogGroups(std::string& desc,
                               const std::vector<CatalogGroup*>& ordered,
                               const std::unordered_set<std::string>& shown) {
  desc += "\n\nNested tools:";
  for (const CatalogGroup* grp : ordered) {
    std::size_t visible_count = 0;
    for (const CatalogEntry& e : grp->entries) {
      if (shown.contains(e.name)) ++visible_count;
    }
    if (!grp->ns_name.empty()) {
      std::string listing;
      if (visible_count == 0) {
        listing = " (tools not listed)";
      } else if (visible_count < grp->entries.size()) {
        listing = " (some tools not listed)";
      }
      desc += "\n\n## " + grp->ns_name + listing;
      if (!grp->ns_desc.empty()) {
        desc += "\n" + grp->ns_desc;
      }
    }
    for (const CatalogEntry& e : grp->entries) {
      if (shown.contains(e.name)) {
        desc += "\n\n" + e.section;
      }
    }
  }
}

}  // namespace

struct ToolPipeline::Impl::HostJob {
  detail::ValidatedCall call;
  BashSessionEnv bash_session_env{};
  CodemodeHostCallback complete{};
  pike::AsyncOp operation{};
  bool concurrent{false};  // bash, grep, find, and dynamic (MCP) tools overlap.
  bool started{false};
  bool cancelled{false};
};

std::vector<CodemodeToolDescriptor>
ToolPipeline::Impl::BuildCodemodeCallableTools() const {
  std::vector<CodemodeToolDescriptor> out;
  for (const detail::ToolSpec& spec : detail::BuiltinToolSpecs()) {
    if (spec.exposure == ToolExposure::kModelOnly ||
        spec.exposure == ToolExposure::kHidden) {
      continue;
    }
    // Core built-in tools are callable from codemode if active (or when
    // codemode itself runs directly in tests). Keep active built-ins plus
    // non-hidden dynamic tools callable; if no built-ins are active due to
    // --no-builtin-tools, omit them.
    if (selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(spec.name)) {
      continue;
    }
    if (IsExcludedBySelection(spec.name)) {
      continue;
    }
    const std::string id = detail::ToCodemodeIdentifier(spec.name);
    out.push_back(CodemodeToolDescriptor{
        .name = std::string{spec.name},
        .js_name = id,
        .description = std::string{spec.description},
        .declaration =
            RenderToolDeclaration(spec.name, spec.description,
                                  spec.parameters_schema, spec.output_summary),
        .parameters_json = std::string{spec.parameters_schema},
        .has_output_schema = spec.has_output_schema,
    });
  }
  for (const std::unique_ptr<DynamicTool>& entry : dynamic_tools) {
    if (entry->exposure == ToolExposure::kHidden ||
        entry->exposure == ToolExposure::kModelOnly) {
      continue;
    }
    if (IsExcludedBySelection(entry->schema.name)) {
      continue;
    }
    const std::string id = detail::ToCodemodeIdentifier(entry->schema.name);
    const std::string output_summary =
        entry->output_schema_json.has_value() ? "object" : "a string";
    CodemodeToolDescriptor desc{
        .name = entry->schema.name,
        .js_name = id,
        .description = entry->schema.description,
        .declaration = RenderToolDeclaration(
            entry->schema.name, entry->schema.description,
            entry->schema.parameters_json, output_summary),
        .parameters_json = entry->schema.parameters_json,
        .has_output_schema = entry->output_schema_json.has_value(),
    };
    if (const auto& ns = entry->tool_namespace; ns.has_value()) {
      desc.namespace_name = ns->name;
      desc.namespace_description = ns->description;
      desc.namespace_instructions = ns->instructions;
      desc.namespace_aliases = ns->aliases;
    }
    out.push_back(std::move(desc));
  }
  return out;
}

std::string ToolPipeline::Impl::BuildCodemodeDescription(
    const std::vector<CodemodeToolDescriptor>& callable, bool mode_only) const {
  std::string desc =
      "Run JavaScript that calls other tools. The input is raw JavaScript "
      "(not JSON, no code fence), run as an async function body in a QuickJS "
      "sandbox: top-level `await` and `return` work. No Node, file system, "
      "network, or timers.\n"
      "- `await tools.<name>({ ...args })` resolves to a string, or an "
      "object if the tool's declaration says so, and rejects with an Error "
      "on failure.\n"
      "- Optional first line: `// @options: {\"max_output_tokens\": 10000, "
      "\"timeout_ms\": 60000}`\n\n"
      "Globals:\n"
      "- `text(value)`, `image(dataUrlOrImageBlock)`, `console.log(...)`, "
      "and top-level `return` add output; `exit()` ends the script.\n"
      "- `store(key, value)` and `load(key)` keep JSON values across "
      "codemode calls.\n"
      "- `ALL_TOOLS`, `await searchTools(query, { limit?, namespace? })`, "
      "`await describeTool(name)`, `await describeNamespace(name)`: find "
      "unlisted tools, such as MCP tools.";
  if (codemode_model_bridge.has_value()) {
    desc += "\n- `models`: classifiers and image generation.";
  }

  std::map<std::string, CatalogGroup> groups;
  for (const CodemodeToolDescriptor& tool : callable) {
    ToolExposure exp = ToolExposure::kDirect;
    if (const detail::ToolSpec* spec = detail::FindTool(tool.name)) {
      exp = spec->exposure;
    } else if (const DynamicTool* dyn = FindDynamic(tool.name)) {
      exp = dyn->exposure;
    }
    if (!mode_only && exp == ToolExposure::kDirect && IsActiveTool(tool.name)) {
      continue;
    }
    if (exp == ToolExposure::kCodemode || exp == ToolExposure::kDeferred) {
      continue;
    }
    const std::string heading =
        tool.js_name == tool.name
            ? ("### `" + tool.js_name + "`")
            : ("### `" + tool.js_name + "` (`" + tool.name + "`)");
    std::string section = heading + "\n" + tool.declaration;
    const std::size_t cost =
        (section.size() + detail::kCharsPerToken - 1) / detail::kCharsPerToken;
    const std::string key = tool.namespace_name.empty()
                                ? std::string{}
                                : ("ns:" + tool.namespace_name);
    auto& grp = groups[key];
    grp.ns_name = tool.namespace_name;
    grp.ns_desc = tool.namespace_description;
    grp.entries.push_back(CatalogEntry{
        .name = tool.name, .section = std::move(section), .cost = cost});
  }

  if (groups.empty()) {
    return desc;
  }

  std::vector<CatalogGroup*> ordered;
  ordered.reserve(groups.size());
  for (auto& [k, grp] : groups) {
    (void)k;
    ordered.push_back(&grp);
  }

  const std::unordered_set<std::string> shown =
      SelectInlineCatalogTools(ordered, selection.codemode_inline_budget);
  AppendInlineCatalogGroups(desc, ordered, shown);
  return desc;
}

ToolOutcome ToolPipeline::Impl::ExecuteCodemode(
    const ToolCallRequest& request, const detail::CodemodeArgs& args,
    const ToolBatchContext& context) {
  const auto started_at = pike::EventLoop::Now();
  const std::chrono::milliseconds timeout =
      args.options.timeout_ms.has_value()
          ? std::chrono::milliseconds{static_cast<std::int64_t>(
                *args.options.timeout_ms)}
          : std::chrono::milliseconds{0};

  CodemodeRunInput run_input{
      .script = args.code,
      .timeout = timeout,
      .tools = BuildCodemodeCallableTools(),
      .initial_store_json = ResolveCodemodeStoreJson(context),
      .models = codemode_model_bridge,
      .host_invoker =
          [this, bash_env = ResolveBashSessionEnv(context)](
              const CodemodeHostCall& call, CodemodeHostCallback complete) {
            return StartHostCall(call, bash_env, std::move(complete));
          },
  };
  auto result = sandbox->Run(run_input);
  const double wall_seconds =
      std::chrono::duration<double>(pike::EventLoop::Now() - started_at)
          .count();
  if (!result.has_value()) {
    return detail::FailOutcome(request, std::move(result.error()));
  }
  return FormatCodemodeSuccess(request, args, config, std::move(*result),
                               wall_seconds);
}

void ToolPipeline::Impl::DrainHostJobs() {
  if (host_draining) {
    return;
  }
  host_draining = true;
  struct ResetFlag {
    explicit ResetFlag(bool& f) : flag(f) {}
    ~ResetFlag() { flag = false; }
    ResetFlag(const ResetFlag&) = delete;
    ResetFlag& operator=(const ResetFlag&) = delete;
    ResetFlag(ResetFlag&&) = delete;
    ResetFlag& operator=(ResetFlag&&) = delete;
    bool& flag;
  } reset_flag{host_draining};

  for (;;) {
    std::shared_ptr<HostJob> next{};
    bool concurrent_in_flight = false;
    bool local_in_flight = false;
    for (const std::shared_ptr<HostJob>& job : host_jobs) {
      if (!job->started) {
        next = job;
        break;
      }
      if (job->concurrent) {
        concurrent_in_flight = true;
      } else {
        local_in_flight = true;
      }
    }
    if (next == nullptr || local_in_flight) {
      return;
    }
    if (!next->concurrent && concurrent_in_flight) {
      return;
    }
    StartHostJob(next);
    if (!next->concurrent) {
      return;
    }
  }
}

void ToolPipeline::Impl::StartHostJob(const std::shared_ptr<HostJob>& job) {
  job->started = true;
  pike::AsyncOp op{};
  if (job->call.spec == nullptr) {
    const bool prefer_structured =
        job->call.dynamic != nullptr &&
        job->call.dynamic->output_schema_json.has_value();
    op = StartDynamicCall(job->call, [this, job,
                                      prefer_structured](ToolOutcome outcome) {
      FinishHostJob(job, ToHostOutcome(std::move(outcome), prefer_structured));
    });
  } else if (job->call.spec->kind == detail::ToolKind::kBash) {
    op = StartBashCall(
        job->call, job->bash_session_env, [this, job](ToolOutcome outcome) {
          FinishHostJob(job, ToHostOutcome(std::move(outcome),
                                           /*prefer_structured=*/true));
        });
  } else if (job->call.spec->kind == detail::ToolKind::kGrep ||
             job->call.spec->kind == detail::ToolKind::kFind) {
    op = StartSearchCall(job->call, [this, job](ToolOutcome outcome) {
      FinishHostJob(job, ToHostOutcome(std::move(outcome),
                                       /*prefer_structured=*/false));
    });
  } else {
    StartLocalJob(job);
    return;
  }
  if (job->cancelled) {
    op.Cancel();
    return;
  }
  job->operation = std::move(op);
}

void ToolPipeline::Impl::StartLocalJob(const std::shared_ptr<HostJob>& job) {
  const bool prefer_structured =
      job->call.spec != nullptr && job->call.spec->has_output_schema;
  const std::shared_ptr<bool> is_alive = alive;
  const pike::OpId timer = loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{0},
      [this, is_alive, job, prefer_structured]() {
        if (!*is_alive) {
          return;
        }
        Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
        ToolOutcome outcome = ExecuteLocalSync(job->call);
        Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
        FinishHostJob(job,
                      ToHostOutcome(std::move(outcome), prefer_structured));
      });
  job->operation = pike::AsyncOp{
      .op = timer,
      .cancel =
          [this, is_alive, timer] {
            if (*is_alive) {
              (void)loop.CancelTimer(timer);
            }
          },
  };
}

void ToolPipeline::Impl::FinishHostJob(const std::shared_ptr<HostJob>& job,
                                       CodemodeHostOutcome outcome) {
  const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
  if (it == host_jobs.end() || job->cancelled) {
    return;
  }
  host_jobs.erase(it);
  CodemodeHostCallback complete = std::move(job->complete);
  complete(std::move(outcome));
  DrainHostJobs();
}

void ToolPipeline::Impl::CancelHostJob(const std::shared_ptr<HostJob>& job) {
  const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
  if (it == host_jobs.end()) {
    return;
  }
  job->cancelled = true;
  host_jobs.erase(it);
  if (job->started) {
    job->operation.Cancel();
  }
}

std::size_t ToolPipeline::Impl::CancelAllHostJobs() {
  if (host_jobs.empty()) {
    return 0;
  }
  const auto jobs = host_jobs;
  std::size_t cancelled = 0;
  for (const auto& job : jobs) {
    CancelHostJob(job);
    ++cancelled;
  }
  return cancelled;
}

pike::AsyncOp ToolPipeline::Impl::StartHostCall(const CodemodeHostCall& call,
                                                const BashSessionEnv& bash_env,
                                                CodemodeHostCallback complete) {
  const auto reject = [&complete](pike::Error error) {
    complete(CodemodeHostOutcome{
        .success = false, .content = {}, .error = std::move(error)});
    return pike::AsyncOp{};
  };
  if (config_error.has_value()) {
    return reject(*config_error);
  }

  ToolCallRequest request{.id = "codemode:" + call.name,
                          .name = call.name,
                          .arguments = call.arguments};
  auto checked = Validate(request, /*from_codemode=*/true);
  if (!checked.has_value()) {
    return reject(std::move(checked.error()));
  }
  if (const pike::Status auth = AuthorizeCall(*checked); !auth.has_value()) {
    return reject(auth.error());
  }

  auto job = std::make_shared<HostJob>();
  job->concurrent = checked->spec == nullptr ||
                    checked->spec->kind == detail::ToolKind::kBash ||
                    checked->spec->kind == detail::ToolKind::kGrep ||
                    checked->spec->kind == detail::ToolKind::kFind;
  job->call = std::move(*checked);
  job->bash_session_env = bash_env;
  job->complete = std::move(complete);
  host_jobs.push_back(job);
  DrainHostJobs();
  const std::shared_ptr<bool> is_alive = alive;
  return pike::AsyncOp{
      .op = job->operation.op,
      .cancel =
          [this, is_alive, job] {
            if (*is_alive) {
              CancelHostJob(job);
            }
          },
  };
}

}  // namespace pike::tools
